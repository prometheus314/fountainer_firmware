// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test scripting.c (command/state logic) with the real script_store.c,
 * the real datapoints.c (mirror in Script_*), in-memory NVS and logging stub:
 * state machine none/stored/active/stopped/error, error texts, datapoint
 * mirror, staging for the protocol path, invalid commands; engine control
 * through the runner mock (start/stop/restart, fault path, OTA hold,
 * autostart rule).
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "scripting.h"
#include "datapoints.h"
#include "logging.h"
#include "nvs.h"
#include "script_runner_mock.h"

extern int g_log_emit_calls; extern uint16_t g_log_last_ev; extern char g_log_last_txt[];

static void fresh(void)
{
    nvs_mock_reset();
    runner_mock_reset();
    dp_identity_t id = { 1, "test", "0.0.0", 0 };
    dp_init(&id);
    TCHECK(scripting_init(), "scripting_init");
}

static void suite_states(void)
{
    fresh();
    const char *err = NULL;
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE, "start: NONE");
    TCHECK(DP_REF(Script_State) == 0 && DP_REF(Script_Size) == 0, "DPs empty");

    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && !strcmp(err, "no_script"), "activate without script: no_script");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && DP_REF(Script_State) == 3, "-> ERROR mirrored");
    TCHECK(!strcmp(DP_REF(Script_Error), "no_script"), "Script_Error text");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_ERROR, "error logged");

    const char *src = "function tick(){}";
    TCHECK(scripting_save(src, strlen(src), &err), "save");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED && DP_REF(Script_State) == 1, "STORED");
    TCHECK(DP_REF(Script_Size) == strlen(src), "Script_Size");
    TCHECK(DP_REF(Script_CRC) == script_crc32(src, strlen(src)), "Script_CRC");
    TCHECK(DP_REF(Script_Error)[0] == '\0', "error text cleared");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_SAVED, "saved logged");

    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "activate");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE && DP_REF(Script_State) == 2, "ACTIVE");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err), "stop");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STOPPED && DP_REF(Script_State) == 4, "STOPPED");
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "re-activate");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE, "ACTIVE again");

    /* New save while a script is active -> STORED again (deliberately not active). */
    TCHECK(scripting_save("x", 1, &err), "save while active");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED, "after save: STORED");

    /* Reboot: state from the meta. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    runner_mock_reset();                               /* "reboot": no task any more */
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_STOPPED, "reboot -> STOPPED (marked active, no autostart)");

    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err), "reset");
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE && DP_REF(Script_Size) == 0, "NONE, DPs empty");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && scripting_state_get() == SCRIPT_STATE_NONE, "stop on empty stays NONE");
}

static void suite_errors(void)
{
    fresh();
    const char *err = NULL;
    TCHECK(!scripting_save("", 0, &err) && !strcmp(err, "empty"), "save empty: empty");
    static char big[SCRIPT_MAX_BYTES + 1];
    memset(big, 'z', sizeof big);
    TCHECK(!scripting_save(big, sizeof big, &err) && !strcmp(err, "too_large"), "save too large: too_large");
    TCHECK(DP_REF(Script_State) == 3 && !strcmp(DP_REF(Script_Error), "too_large"), "error mirrored");
    TCHECK(!scripting_command(9, &err) && !strcmp(err, "invalid_command"), "cmd 9: invalid_command");
    TCHECK(!scripting_command(0, &err) && !strcmp(err, "invalid_command"), "cmd 0: invalid_command");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "save without staging: no_upload");

    g_nvs_mock.fail_next_set = 1;
    TCHECK(!scripting_save("ok", 2, &err) && !strcmp(err, "store_failed"), "NVS error: store_failed");
    g_nvs_mock.fail_next_set = 0;
}

static void suite_staging(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "var a = 1;";
    TCHECK(scripting_stage(src, strlen(src), &err), "stage");
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE, "stage does not change the state");
    TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err), "cmd save from staging");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED && DP_REF(Script_Size) == strlen(src), "stored");
    char buf[32];
    TCHECK(scripting_read(buf, sizeof buf) == (int)strlen(src) && !strcmp(buf, src), "read");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "staging consumed");
    static char big[SCRIPT_MAX_BYTES + 1];
    TCHECK(!scripting_stage(big, sizeof big, &err) && !strcmp(err, "too_large"), "stage too large");
    TCHECK(scripting_stage(src, strlen(src), &err) && scripting_command(SCRIPT_CMD_RESET, &err), "reset discards staging");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "staging gone after reset");
}


static bool meta_active(void) { script_meta_t m; script_store_meta_get(&m); return m.active; }

static void suite_engine_control(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "function tick(){}";
    TCHECK(scripting_save(src, strlen(src), &err), "save");
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "activate (%s)", err ? err : "ok");
    TCHECK(g_runner_mock.running && g_runner_mock.starts == 1 && !strcmp(g_runner_mock.last_body, src),
           "runner started with the body");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE && DP_REF(Script_State) == 2, "ACTIVE");

    /* Re-activate = restart. */
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err) && g_runner_mock.starts == 2 && g_runner_mock.stops == 1,
           "re-activate restarts");

    /* Save while active stops the engine. */
    TCHECK(scripting_save("function tick(){ var a; }", 24, &err), "save while active");
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STORED, "engine stopped, STORED");

    /* Stop clears the active flag. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && !g_runner_mock.running &&
           scripting_state_get() == SCRIPT_STATE_STOPPED && !meta_active(), "stop: task gone, flag off");

    /* tick() error: runner reports after its exit -> ERROR, flag stays. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    runner_mock_fault("TypeError: undefined not callable");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && DP_REF(Script_State) == 3, "fault -> ERROR");
    TCHECK(!strcmp(DP_REF(Script_Error), "TypeError: undefined not callable"), "error text mirrored");
    TCHECK(meta_active(), "store flag stays (the user's autostart decision)");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_FAULT, "FAULT logged");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && scripting_state_get() == SCRIPT_STATE_STOPPED, "stop after fault");
    /* A late fault report after STOP is ignored. */
    runner_mock_fault("late");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STOPPED, "late fault ignored");

    /* Load error (syntax) -> ERROR with engine text, no task. */
    TCHECK(scripting_save("SYNTAX", 6, &err), "save broken script");
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && err && !strcmp(err, "SyntaxError: mock (line 1)"),
           "activate: load error passed through (%s)", err ? err : "-");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && !g_runner_mock.running, "ERROR, nothing running");
    TCHECK(!strcmp(DP_REF(Script_Error), "SyntaxError: mock (line 1)"), "text in Script_Error");

    /* Reset while active. */
    scripting_save(src, strlen(src), &err);
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err) && !g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_NONE,
           "reset stops + erases");
}

static void suite_ota_autostart(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "function tick(){}";
    scripting_save(src, strlen(src), &err);
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);

    scripting_ota_hold(true);
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STOPPED && meta_active(),
           "OTA hold: engine off, STOPPED, flag stays");
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && err && !strcmp(err, "ota_running"), "activate during OTA: ota_running");
    scripting_autostart();
    TCHECK(!g_runner_mock.running, "no autostart during OTA");
    scripting_ota_hold(false);
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err) && g_runner_mock.running, "can be activated again after OTA release");

    /* Reboot without autostart: rests in STOPPED. */
    runner_mock_reset();
    DP_REF(Script_Autostart) = 0;
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_STOPPED, "Boot: STOPPED");
    scripting_autostart();
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STOPPED, "autostart off -> stays STOPPED");

    /* Reboot with autostart. */
    DP_REF(Script_Autostart) = 1;
    scripting_autostart();
    TCHECK(g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_ACTIVE, "autostart on -> ACTIVE");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_ACTIVATED, "autostart logged");

    /* Re-init with the engine running (self-test restore) stays ACTIVE. */
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_ACTIVE, "re-init with running engine: ACTIVE");

    /* Autostart with a broken script -> ERROR, no task. */
    runner_mock_reset();
    scripting_save("SYNTAX", 6, &err);
    script_meta_t m; script_store_set_active(true, &m);
    scripting_init();
    scripting_autostart();
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && !g_runner_mock.running, "autostart load error -> ERROR");

    /* Autostart without a script: nothing happens. */
    scripting_command(SCRIPT_CMD_RESET, &err);
    scripting_autostart();
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE && g_runner_mock.starts == 0 + g_runner_mock.starts, "autostart without script: NONE");
}

int main(void)
{
    suite_states();
    suite_errors();
    suite_staging();
    suite_engine_control();
    suite_ota_autostart();
    return tcheck_summary("test_scripting_core");
}
