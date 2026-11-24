// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_runner — see script_runner.h.
 */
#include "script_runner.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "datapoints.h"
#include "logging.h"
#include "script_arena.h"
#include "script_engine.h"
#include "scripting.h"

static SemaphoreHandle_t      s_hLock;      /* guards s_hTask                      */
static SemaphoreHandle_t      s_hDone;      /* binary: load result / task exit     */
static TaskHandle_t           s_hTask;
static volatile bool          s_bRunning;   /* engine loaded, tick loop active     */
static volatile bool          s_bStopReq;
static const char            *s_pcBody;     /* valid during start() only           */
static size_t                 s_szBody;
static bool                   s_bLoadOk;
static char                   s_acErr[SCRIPT_ENGINE_ERR_MAX];
static void                 (*s_pfnFault)(const char *err);
static script_runner_stats_t  s_stStats;

/* fatal_suspend — Duktape fatal error on the script task: record, log and
 * park the task forever (the heap is not trustworthy any more; a reboot
 * clears it, the pump controller keeps running meanwhile).
 * Called by: script_engine_fatal (script task)
 */
static void fatal_suspend(const char *msg)
{
    script_engine_err_copy(s_acErr, sizeof s_acErr, msg);
    LOG_EMIT0(LOG_LEVEL_ERROR, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_FAULT, s_acErr);
    s_bRunning = false;
    if (s_pfnFault) s_pfnFault(s_acErr);
    for (;;) vTaskSuspend(NULL);
}

/* mirror_stats — Script_Tick_Count/_Tick_Max_Ms/_Mem_Free after a tick.
 * Called by: task_main
 */
static void mirror_stats(void)
{
    size_t fr = 0, mn = 0;
    script_arena_info(&fr, &mn, NULL);
    s_stStats.mem_free     = (uint32_t)fr;
    s_stStats.mem_min_free = (uint32_t)mn;
    s_stStats.stack_free   = (uint32_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
    DP_REF(Script_Tick_Count)   = s_stStats.ticks;
    DP_REF(Script_Tick_Max_Ms)  = s_stStats.tick_max_ms;
    DP_REF(Script_Mem_Free)     = s_stStats.mem_free;
    DP_REF(Script_Mem_Min_Free) = s_stStats.mem_min_free;
    DP_REF(Script_Stack_Free)   = s_stStats.stack_free;
}

/* task_main — load, then tick until stop/fault; exit cleans up.
 *
 * Exit protocol: engine destroyed -> s_hTask cleared under the lock ->
 * s_hDone given (start()/stop() waiters continue) -> fault hook -> delete.
 * The hook runs after the handoff so a concurrent STOP never deadlocks on
 * the scripting mutex (scripting.c ignores a fault once it left ACTIVE).
 * Called by: FreeRTOS (created in script_runner_start)
 * Calls: script_arena_reset, script_engine_*, ulTaskNotifyTake
 */
static void task_main(void *arg)
{
    (void)arg;
    bool fault = false;
    memset(&s_stStats, 0, sizeof s_stStats);

    s_bLoadOk = script_arena_reset() &&
                script_engine_create(s_acErr, sizeof s_acErr) &&
                script_engine_load(s_pcBody, s_szBody, s_acErr, sizeof s_acErr);
    if (s_bLoadOk) {
        s_bRunning = true;
        mirror_stats();
        LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_STARTED,
                  s_szBody, s_stStats.mem_free, "engine started");
    }
    xSemaphoreGive(s_hDone);                       /* start() returns now */

    if (s_bLoadOk) {
        TickType_t period = pdMS_TO_TICKS(SCRIPTING_TICK_MS);
        for (;;) {
            if (ulTaskNotifyTake(pdTRUE, period) > 0 || s_bStopReq) break;
            uint32_t ms = 0;
            bool ok = script_engine_tick(&ms, s_acErr, sizeof s_acErr);
            s_stStats.ticks++;
            if (ms > s_stStats.tick_max_ms) s_stStats.tick_max_ms = (uint16_t)(ms > 0xFFFF ? 0xFFFF : ms);
            if ((s_stStats.ticks % SCRIPTING_GC_EVERY_TICKS) == 0) script_engine_gc();
            mirror_stats();
            if (!ok) { fault = true; break; }
            /* keep the period: subtract the tick's own duration */
            TickType_t used = pdMS_TO_TICKS(ms);
            period = (used < pdMS_TO_TICKS(SCRIPTING_TICK_MS)) ? pdMS_TO_TICKS(SCRIPTING_TICK_MS) - used : 1;
        }
    }

    mirror_stats();                                /* final stack/arena figures */
    script_engine_destroy();
    s_bRunning = false;
    LOG_EMIT4(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_ENGINE,
              s_stStats.ticks, s_stStats.tick_max_ms, s_stStats.stack_free,
              s_stStats.mem_min_free, fault ? "engine exit (fault)" : "engine exit");

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    s_hTask = NULL;
    xSemaphoreGive(s_hLock);
    xSemaphoreGive(s_hDone);
    if (fault && s_pfnFault) s_pfnFault(s_acErr);
    vTaskDelete(NULL);
}

/* ensure_sync — lazily create the semaphores.
 * Called by: script_runner_start
 */
static bool ensure_sync(void)
{
    if (!s_hLock) s_hLock = xSemaphoreCreateMutex();
    if (!s_hDone) s_hDone = xSemaphoreCreateBinary();
    return s_hLock && s_hDone;
}

/* script_runner_start — create the script task and wait until the script is loaded.
 *
 * The task builds the engine in its own context (arena reset, heap, compile
 * and run of the top-level code) and reports through s_hDone. Returns true
 * once the script is loaded and ticking. On failure `err` holds the reason:
 * "no_mem", "already_running", "load_timeout" (no report within
 * SCRIPTING_LOAD_TIMEOUT_MS; the task is asked to stop) or the compile/load
 * error text of the engine. `body` is only borrowed: it must stay valid
 * until this function returns.
 * Called by: engine_start (scripting.c)
 * Calls: ensure_sync, script_engine_fatal_hook_set, xTaskCreatePinnedToCore(task_main)
 * Related: script_runner_stop, task_main
 */
bool script_runner_start(const char *body, size_t len, char *err, size_t errcap)
{
    if (!ensure_sync()) { script_engine_err_copy(err, errcap, "no_mem"); return false; }
    if (s_hTask) { script_engine_err_copy(err, errcap, "already_running"); return false; }

    s_pcBody   = body;
    s_szBody   = len;
    s_bStopReq = false;
    s_bLoadOk  = false;
    s_acErr[0] = '\0';
    script_engine_fatal_hook_set(fatal_suspend);
    while (xSemaphoreTake(s_hDone, 0) == pdTRUE) { /* drain stale signals */ }

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    BaseType_t rc = xTaskCreatePinnedToCore(task_main, "script", SCRIPTING_TASK_STACK, NULL,
                                            SCRIPTING_TASK_PRIO, &s_hTask, SCRIPTING_TASK_CORE);
    if (rc != pdPASS) s_hTask = NULL;
    xSemaphoreGive(s_hLock);
    if (rc != pdPASS) { script_engine_err_copy(err, errcap, "no_mem (task)"); return false; }

    if (xSemaphoreTake(s_hDone, pdMS_TO_TICKS(SCRIPTING_LOAD_TIMEOUT_MS)) != pdTRUE) {
        /* Compile/init did not report back in time: ask it to stop and let it go. */
        s_bStopReq = true;
        script_engine_err_copy(err, errcap, "load_timeout");
        return false;
    }
    if (!s_bLoadOk) {
        /* The task is exiting on its own (second s_hDone follows). */
        xSemaphoreTake(s_hDone, pdMS_TO_TICKS(500));
        script_engine_err_copy(err, errcap, s_acErr);
        return false;
    }
    s_pcBody = NULL;
    return true;
}

/* script_runner_stop — ask the script task to end and wait up to timeout_ms for it.
 *
 * Sets the stop request and wakes the task; the task leaves after the tick
 * in progress, destroys the engine and signals s_hDone. Returns true when no
 * task is (any longer) running, false when it did not end in time (e.g. a
 * tick stuck until the execution timeout fires).
 * Called by: engine_stop (scripting.c)
 * Related: script_runner_start, task_main
 */
bool script_runner_stop(uint32_t timeout_ms)
{
    if (!s_hLock) return true;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    TaskHandle_t h = s_hTask;
    if (h) { s_bStopReq = true; xTaskNotifyGive(h); }
    xSemaphoreGive(s_hLock);
    if (!h) return true;
    if (xSemaphoreTake(s_hDone, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return false;
    return s_hTask == NULL;
}

/* script_runner_running — true while a loaded script is ticking (set/cleared by task_main).
 *
 * Called by: scripting.c (state mirror, hold/resume, fault handling)
 */
bool script_runner_running(void) { return s_bRunning; }

/* script_runner_fault_hook_set — callback for a script that ended with an error.
 *
 * Called from the script task, right before it deletes itself, with the
 * exception text of the failing tick() or the fatal message.
 * Called by: scripting_init (scripting.c, installs on_fault)
 */
void script_runner_fault_hook_set(void (*cb)(const char *err)) { s_pfnFault = cb; }

