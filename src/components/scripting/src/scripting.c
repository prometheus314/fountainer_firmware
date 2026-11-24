// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * scripting — see scripting.h.
 */
#include "scripting.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "datapoints.h"
#include "logging.h"
#include "script_runner.h"
#include "script_proto.h"

#define STOP_TIMEOUT_MS (SCRIPTING_EXEC_TIMEOUT_MS + SCRIPTING_TICK_MS + 1000u)

static SemaphoreHandle_t s_hLock;
static script_state_t    s_eState = SCRIPT_STATE_NONE;
static char             *s_pcStage;      /* staged upload (heap), NULL = none */
static size_t            s_szStage;
static bool              s_bOtaHold;
static char              s_acLastErr[DP_STR_MAX];   /* dynamic error texts (engine) */

/* lock / unlock — scripting mutex (web task vs. protocol tasks vs. script task).
 * Called by: every public function below, on_fault
 */
static bool lock(void)   { return s_hLock && xSemaphoreTake(s_hLock, pdMS_TO_TICKS(2000)) == pdTRUE; }
static void unlock(void) { xSemaphoreGive(s_hLock); }

/* dp_mirror — publish state + meta + error text into the Script_* datapoints.
 *
 * Scalars are plain stores (single writer under the scripting mutex); the
 * STR copy takes the datapoint store lock so a concurrent snapshot never sees
 * a half-written string.
 * Called by: scripting_init, set_error, scripting_save, scripting_command, …
 * Calls: script_store_meta_get, dp_lock/dp_unlock
 */
static void dp_mirror(const char *err)
{
    script_meta_t m;
    script_store_meta_get(&m);
    DP_REF(Script_State) = (uint8_t)s_eState;
    DP_REF(Script_Size)  = m.size;
    DP_REF(Script_CRC)   = m.crc;
    if (dp_lock(pdMS_TO_TICKS(100))) {
        if (err) {
            strncpy(DP_REF(Script_Error), err, DP_STR_MAX - 1);
            DP_REF(Script_Error)[DP_STR_MAX - 1] = '\0';
        } else {
            DP_REF(Script_Error)[0] = '\0';
        }
        dp_unlock();
    }
}

/* set_error — enter ERROR, mirror the reason, log it. Returns false for
 * convenient `return set_error(...)` in the callers. The reason may be a
 * transient buffer: it is copied into s_acLastErr for the caller.
 * Called by: scripting_save, scripting_command, engine_start
 * Calls: dp_mirror, LOG_EMIT0
 */
static bool set_error(const char *reason, const char **err)
{
    if (reason != s_acLastErr) {
        strncpy(s_acLastErr, reason, sizeof s_acLastErr - 1);
        s_acLastErr[sizeof s_acLastErr - 1] = '\0';
    }
    s_eState = SCRIPT_STATE_ERROR;
    dp_mirror(s_acLastErr);
    LOG_EMIT0(LOG_LEVEL_WARN, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_ERROR, s_acLastErr);
    if (err) *err = s_acLastErr;
    return false;
}

/* state_from_meta — resting state from the store (boot / after save): an
 * active-marked script rests in STOPPED until scripting_autostart or a
 * command starts the engine; stored -> STORED, empty -> NONE.
 * Called by: scripting_init, scripting_save
 */
static script_state_t state_from_meta(void)
{
    script_meta_t m;
    script_store_meta_get(&m);
    if (m.size == 0) return SCRIPT_STATE_NONE;
    return m.active ? SCRIPT_STATE_STOPPED : SCRIPT_STATE_STORED;
}

/* stage_free — drop the staged upload.
 * Called by: scripting_stage (replace), scripting_command (save / reset)
 */
static void stage_free(void)
{
    free(s_pcStage);
    s_pcStage = NULL;
    s_szStage = 0;
}

/* engine_stop — stop the engine if it runs (mutex held); no-op otherwise.
 * Logs when the task does not exit in time (it then exits on its own later;
 * a start meanwhile is refused with "already_running").
 * Called by: scripting_save, scripting_command, scripting_ota_hold
 * Calls: script_runner_running, script_runner_stop
 */
static void engine_stop(void)
{
    if (!script_runner_running()) return;
    if (!script_runner_stop(STOP_TIMEOUT_MS))
        LOG_EMIT0(LOG_LEVEL_WARN, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_ERROR, "engine stop timeout");
}

/* engine_start — read the stored body and start the runner (mutex held).
 * ACTIVE on success; ERROR with the load text otherwise.
 * Called by: scripting_command (ACTIVATE), scripting_autostart
 * Calls: script_store_read, script_runner_start, set_error
 */
static bool engine_start(const char **err)
{
    script_meta_t m;
    script_store_meta_get(&m);
    if (m.size == 0) return set_error("no_script", err);
    char *body = malloc((size_t)m.size + 1u);
    if (!body) return set_error("no_mem", err);
    int n = script_store_read(body, (size_t)m.size + 1u);
    if (n <= 0) { free(body); return set_error("no_script", err); }
    bool ok = script_runner_start(body, (size_t)n, s_acLastErr, sizeof s_acLastErr);
    free(body);
    if (!ok) return set_error(s_acLastErr, err);
    s_eState = SCRIPT_STATE_ACTIVE;
    dp_mirror(NULL);
    return true;
}

/* on_fault — script task stopped itself on a tick error. Only counts while
 * we still believe the engine is ACTIVE (a concurrent STOP/RESET wins).
 * Called by: script_runner task (after its exit handshake)
 * Calls: set_error
 */
static void on_fault(const char *text)
{
    if (!lock()) return;
    if (s_eState == SCRIPT_STATE_ACTIVE) {
        set_error(text ? text : "fault", NULL);
        LOG_EMIT0(LOG_LEVEL_WARN, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_FAULT, s_acLastErr);
    }
    unlock();
}

/* scripting_init — mutex + store load + datapoint mirror (no engine start).
 *
 * Returns false when the mutex cannot be created or NVS is unusable; a
 * missing script is a normal NONE. A running engine (re-init from the
 * selftest) keeps ACTIVE.
 * Called by: main_init (after dp_init, before the selftest), selftest
 * Calls: xSemaphoreCreateMutex, script_proto_init, script_store_init, dp_mirror
 */
bool scripting_init(void)
{
    if (!s_hLock) s_hLock = xSemaphoreCreateMutex();
    if (!s_hLock) return false;
    if (!script_proto_init()) return false;
    if (!script_store_init()) return false;
    script_runner_fault_hook_set(on_fault);
    s_eState = script_runner_running() ? SCRIPT_STATE_ACTIVE : state_from_meta();
    dp_mirror(NULL);
    return true;
}

/* scripting_autostart — boot hook: run an active-marked script only when the
 * operator asked for it (Script_Autostart), so a script that provoked a
 * watchdog reboot does not come back by itself.
 * Called by: main_init (after tm_start_all)
 * Calls: engine_start
 */
void scripting_autostart(void)
{
    if (!lock()) return;
    script_meta_t m;
    script_store_meta_get(&m);
    if (m.size > 0 && m.active && DP_REF(Script_Autostart) && !s_bOtaHold &&
        !script_runner_running()) {
        const char *err = NULL;
        if (engine_start(&err))
            LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_ACTIVATED,
                      m.size, m.crc, "script autostart");
    }
    unlock();
}

/* scripting_ota_hold — see scripting.h.
 * Called by: main glue (EVT_OTA_STARTED hold, EVT_OTA_FAILED release)
 * Calls: engine_stop
 */
void scripting_ota_hold(bool hold)
{
    if (!lock()) return;
    s_bOtaHold = hold;
    if (hold && script_runner_running()) {
        engine_stop();
        s_eState = SCRIPT_STATE_STOPPED;          /* store flag untouched */
        dp_mirror(NULL);
        LOG_EMIT0(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_STOPPED, "script stopped (ota)");
    }
    unlock();
}

/* scripting_save — persist a complete body; a running engine is stopped
 * first and the result is STORED (never active: an edited script must be
 * activated deliberately).
 * Called by: web_ui POST /api/script, scripting_command (SAVE)
 * Calls: engine_stop, script_store_save, dp_mirror, LOG_EMIT2
 */
bool scripting_save(const char *body, size_t len, const char **err)
{
    if (!lock()) { if (err) *err = "busy"; return false; }
    bool ok;
    if (len == 0 || !body)            ok = set_error("empty", err);
    else if (len > script_store_max_bytes()) ok = set_error("too_large", err);
    else {
        engine_stop();
        script_meta_t m;
        if (!script_store_save(body, len, &m)) ok = set_error("store_failed", err);
        else {
            s_eState = state_from_meta();          /* STORED */
            dp_mirror(NULL);
            LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_SAVED,
                      m.size, m.crc, "script saved");
            ok = true;
        }
    }
    unlock();
    return ok;
}

/* scripting_stage — keep an upload for a later SCRIPT_CMD_SAVE.
 * Called by: script_proto handle_put (last script_put chunk), host tests
 * Calls: malloc, stage_free
 */
bool scripting_stage(const char *body, size_t len, const char **err)
{
    if (len > script_store_max_bytes()) { if (err) *err = "too_large"; return false; }
    if (!lock()) { if (err) *err = "busy"; return false; }
    stage_free();
    char *p = len ? malloc(len) : NULL;
    bool ok = true;
    if (len && !p) { if (err) *err = "no_mem"; ok = false; }
    else if (len) { memcpy(p, body, len); s_pcStage = p; s_szStage = len; }
    unlock();
    return ok;
}

/* scripting_stage_take — like scripting_stage, but adopts the heap buffer
 * (no second copy of a 16-kB body); the caller must not touch it afterwards.
 * On failure the buffer is freed here.
 * Called by: script_proto handle_put (assembled chunk buffer)
 * Calls: stage_free
 */
bool scripting_stage_take(char *heap_body, size_t len, const char **err)
{
    if (!heap_body || len == 0) { free(heap_body); if (err) *err = "empty"; return false; }
    if (len > script_store_max_bytes()) { free(heap_body); if (err) *err = "too_large"; return false; }
    if (!lock()) { free(heap_body); if (err) *err = "busy"; return false; }
    stage_free();
    s_pcStage = heap_body; s_szStage = len;
    unlock();
    return true;
}

/* scripting_command — execute a Script_Command value.
 *
 * 1 SAVE: staged upload -> store (STORED); 2 ACTIVATE: store must hold a
 * script -> engine (re)started -> ACTIVE, or ERROR with the load text;
 * 3 RESET: stop + erase -> NONE; 4 STOP: stop, clear the active flag ->
 * STOPPED (NONE when nothing is stored). Each outcome is mirrored into the
 * datapoints and logged.
 * Called by: task_com_apply_dp_write (after the batch), web_ui buttons
 * Calls: scripting_save, engine_start/engine_stop, script_store_*
 */
bool scripting_command(uint8_t cmd, const char **err)
{
    if (err) *err = NULL;
    if (cmd == SCRIPT_CMD_SAVE) {
        if (!lock()) { if (err) *err = "busy"; return false; }
        char  *p = s_pcStage; size_t n = s_szStage;
        s_pcStage = NULL; s_szStage = 0;
        if (!p) {                      /* state/error text change only under the mutex */
            bool bRet = set_error("no_upload", err);
            unlock();
            return bRet;
        }
        unlock();
        bool ok = scripting_save(p, n, err);
        free(p);
        return ok;
    }
    if (!lock()) { if (err) *err = "busy"; return false; }
    bool ok = true;
    script_meta_t m;
    switch (cmd) {
    case SCRIPT_CMD_ACTIVATE:
        script_store_meta_get(&m);
        if (m.size == 0)                              ok = set_error("no_script", err);
        else if (s_bOtaHold)                          ok = set_error("ota_running", err);
        else if (!script_store_set_active(true, &m))  ok = set_error("store_failed", err);
        else {
            engine_stop();                             /* re-activate = restart */
            ok = engine_start(err);
            if (ok)
                LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_ACTIVATED,
                          m.size, m.crc, "script activated");
        }
        break;
    case SCRIPT_CMD_RESET:
        stage_free();
        script_proto_abort();                      /* open chunk transfer, too */
        engine_stop();
        if (!script_store_erase(&m)) ok = set_error("store_failed", err);
        else {
            s_eState = SCRIPT_STATE_NONE;
            dp_mirror(NULL);
            LOG_EMIT0(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_RESET, "script reset");
        }
        break;
    case SCRIPT_CMD_STOP:
        engine_stop();
        script_store_meta_get(&m);
        if (m.size == 0) { s_eState = SCRIPT_STATE_NONE; dp_mirror(NULL); }
        else if (!script_store_set_active(false, &m)) ok = set_error("store_failed", err);
        else {
            s_eState = SCRIPT_STATE_STOPPED;
            dp_mirror(NULL);
            LOG_EMIT0(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_STOPPED, "script stopped");
        }
        break;
    default:
        if (err) *err = "invalid_command";
        ok = false;                    /* no state change for an unknown value */
        break;
    }
    unlock();
    return ok;
}

/* scripting_read — stored body into dst.
 * Called by: selftest (the web UI streams via scripting_read_range)
 * Calls: script_store_read
 */
int scripting_read(char *dst, size_t cap)
{
    if (!lock()) return -1;
    int n = script_store_read(dst, cap);
    unlock();
    return n;
}

/* scripting_read_range — part of the stored body (no NUL), mutex held.
 * Called by: script_proto handle_get, web_ui GET /api/script (streamed)
 * Calls: script_store_read_range
 */
int scripting_read_range(char *dst, size_t off, size_t len)
{
    if (!lock()) return -1;
    int n = script_store_read_range(dst, off, len);
    unlock();
    return n;
}

/* scripting_state_get — current SCRIPT_STATE_* (same value as datapoint Script_State).
 *
 * Unlocked single-word read.
 * Called by: on-target self-test (src/selftest/selftest.c), host test
 */
script_state_t scripting_state_get(void) { return s_eState; }
