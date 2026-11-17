// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the task manager (src/components/task_manager): the real
 * task_manager.c on the FreeRTOS mock. Tasks are not scheduled — the test
 * runs the wrapper body with mock_task_run() and steers it through the
 * delay hook (one call per completed cycle), so cycle counts, runtimes and
 * the stop sequence are exact.
 *
 * Covers: init, registration checks, start/stop state machine incl. task
 * creation failure and restart, callback order and context accessors,
 * cycle runtime measurement, overrun and stack-low supervision events,
 * TWDT feeding, start_all/stop_all and the diagnosis getters.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "task_manager.h"
#include "stub_event_log.h"
#include "tcheck.h"

/* ---- instrumented callbacks ------------------------------------------------ */
static char     s_acTrace[128];         /* 'S' start, 'C' cycle, 'X' stop      */
static int      s_iCycles;
static uint32_t s_ulCycleCostMs;        /* simulated runtime of one cycle      */
static esp_err_t s_xCycleRet;
static void    *s_pvSeenArg;
static tm_task_id_t s_ulSeenId;
static bool     s_bSeenStopFlag;
static int      s_iArg;                 /* user_arg target                     */

static void trace(char c)
{
    size_t n = strlen(s_acTrace);
    if (n + 1 < sizeof s_acTrace) { s_acTrace[n] = c; s_acTrace[n + 1] = '\0'; }
}
static esp_err_t on_start(tm_task_ctx_t *c) { (void)c; trace('S'); return ESP_OK; }
static esp_err_t on_stop(tm_task_ctx_t *c)
{
    trace('X');
    s_bSeenStopFlag = tm_should_stop(c);
    return ESP_OK;
}
static esp_err_t on_cycle(tm_task_ctx_t *c)
{
    trace('C');
    s_iCycles++;
    s_pvSeenArg = tm_get_arg(c);
    s_ulSeenId  = tm_get_id(c);
    g_mock_time_us += (int64_t)s_ulCycleCostMs * 1000;
    return s_xCycleRet;
}

/* ---- delay hook: stop the task under test after N cycles -------------------- */
static tm_task_id_t s_ulHookId;
static int          s_iStopAfter;       /* cycles to run before requesting stop */
static esp_err_t    s_xStopRet;
static tm_task_state_t s_eStateInLoop, s_eStateAfterStopReq;
static TickType_t   s_xLastDelay;

static bool hook_stop_after(TickType_t ticks)
{
    s_xLastDelay = ticks;
    g_mock_time_us += (int64_t)ticks * 1000;
    s_eStateInLoop = tm_get_state(s_ulHookId);
    if (g_mock_rtos.delay_calls >= s_iStopAfter) {
        s_xStopRet = tm_stop(s_ulHookId, 0);     /* task cannot finish "now" -> timeout */
        s_eStateAfterStopReq = tm_get_state(s_ulHookId);
    }
    return true;
}

/* Run task `id` for `cycles` cycles followed by a cooperative stop. */
static void run_cycles(tm_task_id_t id, int cycles)
{
    s_ulHookId = id;
    s_iStopAfter = cycles;
    s_xStopRet = ESP_FAIL;
    g_mock_rtos.delay_calls = 0;
    g_mock_rtos.delay_hook = hook_stop_after;
    mock_task_run(tm_get_handle(id));
    g_mock_rtos.delay_hook = NULL;
}

static const tm_periodic_task_def_t s_stDef = {
    .name = "t_measure", .on_start = on_start, .on_cycle = on_cycle, .on_stop = on_stop,
    .user_arg = &s_iArg, .period_ms = 200, .max_runtime_ms = 50, .stack_size = 4096,
    .priority = 5, .core_id = 1, .twdt_subscribe = false,
};

static int task_info_id(const stub_event_t *e)
{
    evt_task_info_t st; memcpy(&st, e->data, sizeof st); return st.ucTaskId;
}
static int task_info_reason(const stub_event_t *e)
{
    evt_task_info_t st; memcpy(&st, e->data, sizeof st); return st.slReason;
}

/* ---- suites ---------------------------------------------------------------- */

static void suite_init_register(void)
{
    TCHECK(tm_register_periodic(0, &s_stDef) == ESP_ERR_INVALID_STATE, "register before init -> INVALID_STATE");
    TCHECK(tm_start(0) == ESP_ERR_INVALID_STATE, "start before init -> INVALID_STATE");
    TCHECK(tm_stop(0, 0) == ESP_ERR_INVALID_STATE, "stop before init -> INVALID_STATE");
    TCHECK(tm_start_all() == ESP_OK, "start_all with an empty table is a no-op");

    g_mock_rtos.sem_create_fail = 1;
    TCHECK(tm_init() == ESP_ERR_NO_MEM, "init: mutex allocation failure -> NO_MEM");
    TCHECK(tm_init() == ESP_OK, "init succeeds on retry");
    TCHECK(tm_init() == ESP_ERR_INVALID_STATE, "second init -> INVALID_STATE");

    tm_periodic_task_def_t d = s_stDef;
    TCHECK(tm_register_periodic(TASK_MANAGER_MAX_TASKS, &d) == ESP_ERR_INVALID_ARG, "id 8 rejected");
    TCHECK(tm_register_periodic(0, NULL) == ESP_ERR_INVALID_ARG, "NULL definition rejected");
    d = s_stDef; d.name = NULL;
    TCHECK(tm_register_periodic(0, &d) == ESP_ERR_INVALID_ARG, "missing name rejected");
    d = s_stDef; d.on_cycle = NULL;
    TCHECK(tm_register_periodic(0, &d) == ESP_ERR_INVALID_ARG, "missing on_cycle rejected");
    d = s_stDef; d.period_ms = 0;
    TCHECK(tm_register_periodic(0, &d) == ESP_ERR_INVALID_ARG, "period 0 rejected");
    d = s_stDef; d.stack_size = 0;
    TCHECK(tm_register_periodic(0, &d) == ESP_ERR_INVALID_ARG, "stack size 0 rejected");
    TCHECK(tm_get_state(0) == TM_STATE_UNUSED, "rejected registrations leave the slot unused");

    g_mock_rtos.sem_create_fail = 1;
    TCHECK(tm_register_periodic(0, &s_stDef) == ESP_ERR_NO_MEM, "register: semaphore failure -> NO_MEM");
    TCHECK(tm_get_state(0) == TM_STATE_UNUSED, "slot still unused after NO_MEM");
    TCHECK(tm_start(0) == ESP_ERR_INVALID_STATE, "start of an unregistered slot -> INVALID_STATE");
    TCHECK(tm_stop(0, 0) == ESP_ERR_INVALID_STATE, "stop of an unregistered slot -> INVALID_STATE");

    TCHECK(tm_register_periodic(0, &s_stDef) == ESP_OK, "register slot 0");
    TCHECK(tm_get_state(0) == TM_STATE_REGISTERED, "state REGISTERED");
    TCHECK(tm_register_periodic(0, &s_stDef) == ESP_ERR_INVALID_STATE, "registering twice -> INVALID_STATE");
    TCHECK(tm_get_handle(0) == NULL && tm_get_stack_watermark(0) == 0 && tm_get_last_cycle_ms(0) == 0,
           "no handle / watermark / runtime before start");
    TCHECK(tm_stop(0, 0) == ESP_OK, "stop of a registered but not running task is OK");

    TCHECK(tm_start(TASK_MANAGER_MAX_TASKS) == ESP_ERR_INVALID_ARG, "start id 8 rejected");
    TCHECK(tm_stop(TASK_MANAGER_MAX_TASKS, 0) == ESP_ERR_INVALID_ARG, "stop id 8 rejected");
    TCHECK(tm_get_state(99) == TM_STATE_UNUSED && tm_get_handle(99) == NULL &&
           tm_get_last_cycle_ms(99) == 0 && tm_get_stack_watermark(99) == 0, "getters tolerate bad ids");
    TCHECK(tm_should_stop(NULL) == true && tm_get_arg(NULL) == NULL &&
           tm_get_id(NULL) == TASK_MANAGER_MAX_TASKS, "context accessors tolerate NULL");
}

static void suite_start_and_cycles(void)
{
    g_mock_rtos.task_create_fail = 1;
    TCHECK(tm_start(0) == ESP_ERR_NO_MEM, "start: task creation failure -> NO_MEM");
    TCHECK(tm_get_state(0) == TM_STATE_STOPPED && tm_get_handle(0) == NULL, "slot STOPPED, no handle");

    TCHECK(tm_start(0) == ESP_OK, "start succeeds on retry");
    TaskHandle_t h = tm_get_handle(0);
    TCHECK(h != NULL, "handle available after start");
    if (!h) return;
    TCHECK(strcmp(h->name, "t_measure") == 0 && h->stack == 4096 && h->prio == 5 && h->core == 1,
           "task created with name/stack/priority/core of the definition");
    TCHECK(tm_start(0) == ESP_ERR_INVALID_STATE, "starting a running task -> INVALID_STATE");

    /* Three cycles of 20 ms each, then a cooperative stop. */
    stub_rec_clear();
    s_acTrace[0] = '\0'; s_iCycles = 0; s_ulCycleCostMs = 20; s_xCycleRet = ESP_OK;
    g_mock_rtos.stack_watermark = 1024;
    run_cycles(0, 3);
    TCHECK(strcmp(s_acTrace, "SCCCX") == 0, "callback order start, 3 cycles, stop (%s)", s_acTrace);
    TCHECK(s_pvSeenArg == &s_iArg && s_ulSeenId == 0, "callbacks see user_arg and their slot id");
    TCHECK(s_xLastDelay == 200, "cycle grid is the period (%u ticks)", (unsigned)s_xLastDelay);
    TCHECK(s_eStateInLoop == TM_STATE_RUNNING, "state RUNNING while cycling");
    TCHECK(s_xStopRet == ESP_ERR_TIMEOUT, "stop with a timeout the task cannot meet -> TIMEOUT");
    TCHECK(s_eStateAfterStopReq == TM_STATE_STOPPING, "state STOPPING after the request");
    TCHECK(s_bSeenStopFlag, "tm_should_stop is true inside on_stop");
    TCHECK(tm_get_state(0) == TM_STATE_STOPPED && tm_get_handle(0) == NULL, "STOPPED and handle cleared after exit");
    TCHECK(h->deleted, "wrapper deleted its own task");
    TCHECK(h->notifies == 1, "stop request notified the task once");
    TCHECK(tm_get_last_cycle_ms(0) == 20, "last cycle runtime 20 ms (%u)", (unsigned)tm_get_last_cycle_ms(0));
    TCHECK(stub_event_n(EVT_TASK_STARTED) == 1 && stub_event_n(EVT_TASK_STOPPED) == 1,
           "one STARTED and one STOPPED event");
    TCHECK(stub_event_n(EVT_TASK_CYCLE_OVERRUN) == 0 && stub_event_n(EVT_TASK_STACK_LOW) == 0,
           "no supervision events within budget");
    TCHECK(g_stub_event_count == 2 && g_stub_events[0].ev == EVT_TASK_STARTED &&
           g_stub_events[0].len == sizeof(evt_task_info_t) && task_info_id(&g_stub_events[0]) == 0,
           "STARTED carries evt_task_info_t with the task id");
    TCHECK(g_mock_rtos.twdt_add == 0 && g_mock_rtos.twdt_reset == 0, "TWDT untouched without twdt_subscribe");

    /* The finished token is waiting: a late stop returns OK at once. */
    TCHECK(tm_stop(0, 0) == ESP_OK, "stop after the task exited is OK");
    TCHECK(tm_get_stack_watermark(0) == 0, "watermark 0 while not running");
}

static void suite_restart_and_supervision(void)
{
    /* Restart: the stale finished-token must not satisfy the next stop. */
    TCHECK(tm_start(0) == ESP_OK, "restart after stop");
    TaskHandle_t h = tm_get_handle(0);
    if (!h) { TCHECK(false, "no handle after restart"); return; }
    TCHECK(tm_get_stack_watermark(0) == g_mock_rtos.stack_watermark, "watermark of the running task");

    /* Budget is 50 ms: a 51-ms cycle overruns, exactly 50 ms does not. */
    stub_rec_clear();
    s_acTrace[0] = '\0'; s_ulCycleCostMs = 50;
    run_cycles(0, 2);
    TCHECK(s_xStopRet == ESP_ERR_TIMEOUT, "stale token was drained on restart (stop times out again)");
    TCHECK(stub_event_n(EVT_TASK_CYCLE_OVERRUN) == 0, "runtime == budget is not an overrun");

    TCHECK(tm_start(0) == ESP_OK, "restart");
    stub_rec_clear();
    s_ulCycleCostMs = 51;
    g_mock_rtos.stack_watermark = TM_STACK_LOW_WATERMARK_WORDS;      /* exactly at the limit */
    run_cycles(0, 3);
    TCHECK(stub_event_n(EVT_TASK_CYCLE_OVERRUN) == 3, "every overrunning cycle is reported (%d)",
           stub_event_n(EVT_TASK_CYCLE_OVERRUN));
    const stub_event_t *e = stub_event_last(EVT_TASK_CYCLE_OVERRUN);
    TCHECK(e && task_info_id(e) == 0 && task_info_reason(e) == 51, "overrun event carries id and runtime");
    TCHECK(tm_get_last_cycle_ms(0) == 51, "last cycle runtime 51 ms");
    TCHECK(stub_event_n(EVT_TASK_STACK_LOW) == 0, "watermark == threshold is not low");

    /* Stack low: reported once (edge), not every cycle. */
    TCHECK(tm_start(0) == ESP_OK, "restart");
    stub_rec_clear();
    s_ulCycleCostMs = 0;
    g_mock_rtos.stack_watermark = TM_STACK_LOW_WATERMARK_WORDS - 1;
    run_cycles(0, 4);
    TCHECK(stub_event_n(EVT_TASK_STACK_LOW) == 1, "stack low reported once in 4 cycles (%d)",
           stub_event_n(EVT_TASK_STACK_LOW));
    e = stub_event_last(EVT_TASK_STACK_LOW);
    TCHECK(e && task_info_reason(e) == TM_STACK_LOW_WATERMARK_WORDS - 1, "stack-low event carries the free words");
    g_mock_rtos.stack_watermark = 1024;

    /* A failing cycle does not stop the task. */
    TCHECK(tm_start(0) == ESP_OK, "restart");
    s_iCycles = 0; s_xCycleRet = ESP_FAIL;
    run_cycles(0, 3);
    TCHECK(s_iCycles == 3, "cycles continue although on_cycle returns an error");
    s_xCycleRet = ESP_OK;

    /* Stop requested before the task ever ran: no cycle, but start/stop hooks. */
    TCHECK(tm_start(0) == ESP_OK, "restart");
    h = tm_get_handle(0);
    TCHECK(tm_stop(0, 10) == ESP_ERR_TIMEOUT, "stop before the first cycle times out (task not scheduled)");
    s_acTrace[0] = '\0';
    mock_task_run(h);
    TCHECK(strcmp(s_acTrace, "SX") == 0, "start and stop hooks without a cycle (%s)", s_acTrace);
    TCHECK(tm_get_state(0) == TM_STATE_STOPPED, "STOPPED");
    TCHECK(tm_stop(0, 0) == ESP_OK, "stop again -> OK");
}

static void suite_twdt_and_optional_hooks(void)
{
    /* Slot 3: TWDT-subscribed, no start/stop hooks, sub-tick period. */
    tm_periodic_task_def_t d = { .name = "a_task_name_longer_than_fifteen", .on_cycle = on_cycle,
                                 .period_ms = 1, .stack_size = 2048, .priority = 3,
                                 .core_id = tskNO_AFFINITY, .twdt_subscribe = true };
    TCHECK(tm_register_periodic(3, &d) == ESP_OK, "register slot 3 (TWDT, no optional hooks)");
    d.name = NULL;                                   /* definition was copied */
    TCHECK(tm_start(3) == ESP_OK, "start slot 3");
    TaskHandle_t h = tm_get_handle(3);
    if (!h) { TCHECK(false, "no handle"); return; }
    TCHECK(strlen(h->name) == configMAX_TASK_NAME_LEN - 1, "long name truncated to the FreeRTOS limit");
    TCHECK(h->core == tskNO_AFFINITY, "no core affinity passed through");

    stub_rec_clear();
    s_acTrace[0] = '\0'; s_ulCycleCostMs = 500;      /* max_runtime 0 = unlimited */
    run_cycles(3, 5);
    TCHECK(strcmp(s_acTrace, "CCCCC") == 0, "5 cycles without start/stop hooks (%s)", s_acTrace);
    TCHECK(s_ulSeenId == 3 && s_pvSeenArg == NULL, "slot id 3, NULL user_arg");
    TCHECK(g_mock_rtos.twdt_add == 1 && g_mock_rtos.twdt_delete == 1, "TWDT subscribed once and unsubscribed on stop");
    TCHECK(g_mock_rtos.twdt_reset == 5, "TWDT fed once per completed cycle (%d)", g_mock_rtos.twdt_reset);
    TCHECK(stub_event_n(EVT_TASK_CYCLE_OVERRUN) == 0, "no overrun event with an unlimited budget");
    TCHECK(tm_get_last_cycle_ms(3) == 500 && tm_get_last_cycle_ms(0) != 500, "runtime is tracked per slot");
    TCHECK(s_xLastDelay == 1, "1-ms period -> 1 tick");
    s_ulCycleCostMs = 0;
}

static void suite_start_stop_all(void)
{
    /* Slots 0 and 3 are registered and stopped. */
    int n0 = g_mock_rtos.task_count;
    TCHECK(tm_start_all() == ESP_OK, "start_all");
    TCHECK(g_mock_rtos.task_count == n0 + 2, "start_all created the two registered tasks only");
    TCHECK(tm_get_handle(0) && tm_get_handle(3) && !tm_get_handle(1), "handles for slots 0 and 3");
    TCHECK(tm_start_all() == ESP_ERR_INVALID_STATE, "start_all on running tasks reports the first error");

    TCHECK(tm_stop_all(0) == ESP_ERR_TIMEOUT, "stop_all stops at the first task that does not finish");
    TCHECK(tm_get_state(0) == TM_STATE_STOPPING, "slot 0 STOPPING");
    TCHECK(tm_get_state(3) != TM_STATE_STOPPING, "slot 3 not asked yet (stop_all aborted)");
    TaskHandle_t h0 = tm_get_handle(0), h3 = tm_get_handle(3);
    mock_task_run(h0);
    TCHECK(tm_stop_all(0) == ESP_ERR_TIMEOUT, "second stop_all: slot 0 done, slot 3 pending");
    mock_task_run(h3);
    TCHECK(tm_stop_all(0) == ESP_OK, "stop_all OK once every task exited");
    TCHECK(tm_get_state(0) == TM_STATE_STOPPED && tm_get_state(3) == TM_STATE_STOPPED, "both STOPPED");

    /* start_all stops at the first failing creation. */
    g_mock_rtos.task_create_fail = 1;
    TCHECK(tm_start_all() == ESP_ERR_NO_MEM, "start_all: creation failure -> NO_MEM");
    TCHECK(!tm_get_handle(0) && !tm_get_handle(3), "no task started after the failure");
}

int main(void)
{
    mock_rtos_reset();
    suite_init_register();
    suite_start_and_cycles();
    suite_restart_and_supervision();
    suite_twdt_and_optional_hooks();
    suite_start_stop_all();
    TCHECK(g_mock_rtos.mutex_deadlocks == 0, "bookkeeping mutex never taken twice (%d)", g_mock_rtos.mutex_deadlocks);
    return tcheck_summary("test_task_manager");
}
