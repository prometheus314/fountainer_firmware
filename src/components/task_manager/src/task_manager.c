// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "task_manager.h"

#include <string.h>
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "event_manager.h"

/* task_manager.c — periodic-task runner with supervision (see task_manager.h).
 *
 * Each registered slot (s_astSlots[id], id from src/main/task_table.h) becomes one
 * FreeRTOS task whose body is tm_task_wrapper: on_start once, then on_cycle on a
 * fixed xTaskDelayUntil grid until a cooperative stop, then on_stop. Per cycle the
 * wrapper measures the runtime (EVT_TASK_CYCLE_OVERRUN when above the budget),
 * checks its own stack watermark (EVT_TASK_STACK_LOW once) and feeds the ESP-IDF
 * TWDT if subscribed. s_hLock guards slot bookkeeping (state/handle) only; the
 * application callbacks run without it. Project tasks: measure (5 s), monitor (5 s),
 * pump (200 ms), canopen (10 ms) — their app_watchdog heartbeats are issued by the
 * task_table.c wrappers after a successful cycle, not here.
 */
static const char *TAG = "task_mgr";

/* Opaque context handed to the callbacks (lives on the wrapper's stack). */
struct tm_task_ctx {
    tm_task_id_t ulId;      /* slot id (tm_get_id)       */
    void *pvUserArg;        /* def->user_arg (tm_get_arg) */
};

/* One registered periodic task. */
typedef struct {
    bool bUsed;                            /* slot registered                     */
    char strName[configMAX_TASK_NAME_LEN]; /* FreeRTOS task name                  */

    tm_task_callback_t pfnStart, pfnCycle, pfnStop;   /* from the definition      */
    void *pvUserArg;

    uint32_t ulPeriodMs;                   /* cycle period                        */
    TickType_t xPeriodTicks;               /* same in ticks (>= 1)                */
    uint32_t ulMaxRuntimeMs;               /* per-cycle budget, 0 = unlimited     */
    uint32_t ulStackSize;                  /* bytes                               */
    UBaseType_t uxPriority;
    BaseType_t xCoreId;                    /* 0 / 1 / tskNO_AFFINITY              */
    bool bTwdt;                            /* subscribe wrapper task to the TWDT  */

    TaskHandle_t hTask;                    /* NULL while not running              */
    SemaphoreHandle_t hFinished;           /* given once by the wrapper on exit   */
    volatile bool bStopRequested;          /* cooperative stop flag               */
    tm_task_state_t eState;

    volatile uint32_t ulLastCycleMs;   /* runtime of the last on_cycle       */
    bool bStackWarned;                 /* edge trigger for EVT_TASK_STACK_LOW */
} tm_slot_t;

static tm_slot_t s_astSlots[TASK_MANAGER_MAX_TASKS];   /* indexed by tm_task_id_t */
static SemaphoreHandle_t s_hLock;                      /* guards slot bookkeeping */

/* id_valid — range check against TASK_MANAGER_MAX_TASKS (8).
 *
 * Called by: every public tm_* function
 */
static bool id_valid(tm_task_id_t ulId) { return ulId < TASK_MANAGER_MAX_TASKS; }

/* publish_task_event — publish an EVT_TASK_* with evt_task_info_t {id, reason}.
 *
 * Called by: tm_task_wrapper (started/stopped/overrun/stack low)
 * Calls: event_manager_publish
 * Related: logging_bridge.c turns these into LOG_EVT_TASK_* records
 */
static void publish_task_event(system_event_t eEvent, tm_task_id_t ulId, int slReason)
{
    evt_task_info_t stInfo = { .ucTaskId = (unsigned char)ulId, .slReason = slReason };
    event_manager_publish(eEvent, &stInfo, sizeof(stInfo));
}

/* tm_task_wrapper — FreeRTOS task body shared by all managed tasks.
 *
 * Owns the loop, the fixed time grid, supervision and cooperative stop.
 * Sequence: state RUNNING -> optional TWDT subscribe -> on_start -> EVT_TASK_STARTED
 * -> loop { on_cycle (return code only logged); measure runtime -> ulLastCycleMs;
 * overrun / stack-low events; TWDT reset AFTER the completed cycle;
 * xTaskDelayUntil(period) } while !bStopRequested -> on_stop -> TWDT unsubscribe ->
 * EVT_TASK_STOPPED -> slot STOPPED, hFinished given, vTaskDelete(self).
 * Note: xTaskDelayUntil catches up without sleeping after a long cycle, so an
 * overrunning task runs back-to-back cycles until it is on grid again. The stop
 * notification from tm_stop (xTaskNotify) is not waited on anywhere — the flag is
 * polled once per period, so stopping takes up to one period.
 * Called by: FreeRTOS (created in tm_start, pinned per def->core_id)
 * Calls: pfnStart/pfnCycle/pfnStop, esp_task_wdt_add/reset/delete, publish_task_event
 * Related: task_table.c cycle wrappers (wd_heartbeat after ESP_OK), main_monitor_cycle
 */
static void tm_task_wrapper(void *pvParam)
{
    tm_task_id_t ulId = (tm_task_id_t)(uintptr_t)pvParam;
    tm_slot_t *pstSlot = &s_astSlots[ulId];

    tm_task_ctx_t stCtx = { .ulId = ulId, .pvUserArg = pstSlot->pvUserArg };

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    pstSlot->eState = TM_STATE_RUNNING;
    xSemaphoreGive(s_hLock);

    if (pstSlot->bTwdt) esp_task_wdt_add(NULL);
    if (pstSlot->pfnStart) (void)pstSlot->pfnStart(&stCtx);
    publish_task_event(EVT_TASK_STARTED, ulId, 0);

    TickType_t xLastWake = xTaskGetTickCount();

    while (!pstSlot->bStopRequested) {
        int64_t llT0 = esp_timer_get_time();
        if (pstSlot->pfnCycle) {
            esp_err_t err = pstSlot->pfnCycle(&stCtx);
            if (err != ESP_OK)
                ESP_LOGW(TAG, "task '%s' cycle returned %s",
                         pstSlot->strName, esp_err_to_name(err));
        }
        uint32_t ulDtMs = (uint32_t)((esp_timer_get_time() - llT0) / 1000);
        pstSlot->ulLastCycleMs = ulDtMs;

        /* Supervision: per-cycle runtime budget + own stack watermark. */
        if (pstSlot->ulMaxRuntimeMs && ulDtMs > pstSlot->ulMaxRuntimeMs) {
            ESP_LOGW(TAG, "task '%s' cycle overrun: %u ms (budget %u ms)",
                     pstSlot->strName, (unsigned)ulDtMs,
                     (unsigned)pstSlot->ulMaxRuntimeMs);
            publish_task_event(EVT_TASK_CYCLE_OVERRUN, ulId, (int)ulDtMs);
        }
        UBaseType_t uxFree = uxTaskGetStackHighWaterMark(NULL);
        if (uxFree < TM_STACK_LOW_WATERMARK_WORDS && !pstSlot->bStackWarned) {
            ESP_LOGW(TAG, "task '%s' stack low: %u words free",
                     pstSlot->strName, (unsigned)uxFree);
            publish_task_event(EVT_TASK_STACK_LOW, ulId, (int)uxFree);
            pstSlot->bStackWarned = true;
        }

        /* TWDT only AFTER a completed cycle (never feed it blindly). */
        if (pstSlot->bTwdt) esp_task_wdt_reset();

        xTaskDelayUntil(&xLastWake, pstSlot->xPeriodTicks);
    }

    if (pstSlot->pfnStop) (void)pstSlot->pfnStop(&stCtx);
    if (pstSlot->bTwdt) esp_task_wdt_delete(NULL);
    publish_task_event(EVT_TASK_STOPPED, ulId, 0);

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    pstSlot->hTask = NULL;
    pstSlot->bStopRequested = false;
    pstSlot->eState = TM_STATE_STOPPED;
    xSemaphoreGive(s_hLock);

    xSemaphoreGive(pstSlot->hFinished);
    vTaskDelete(NULL);
}

/* tm_init — clear the slot table and create the bookkeeping mutex (once).
 *
 * ESP_ERR_INVALID_STATE on a second call, ESP_ERR_NO_MEM if the mutex fails.
 * Called by: main_init (main.c), before task_table_register_all
 */
esp_err_t tm_init(void)
{
    if (s_hLock) return ESP_ERR_INVALID_STATE;
    memset(s_astSlots, 0, sizeof(s_astSlots));
    s_hLock = xSemaphoreCreateMutex();
    return s_hLock ? ESP_OK : ESP_ERR_NO_MEM;
}

/* tm_register_periodic — copy a task definition into slot ulId (state REGISTERED).
 *
 * Requires name, on_cycle, period_ms > 0 and stack_size > 0; a slot can be
 * registered only once (ESP_ERR_INVALID_STATE). Creates the per-slot hFinished
 * binary semaphore. The definition is copied, so the caller's struct may be const /
 * static. Does not start the task.
 * Called by: task_table_register_all (main/task_table.c) for every TM_TASK_* id
 * Related: tm_start / tm_start_all
 */
esp_err_t tm_register_periodic(tm_task_id_t ulId, const tm_periodic_task_def_t *pstDef)
{
    if (!id_valid(ulId))                                   return ESP_ERR_INVALID_ARG;
    if (!pstDef || !pstDef->name || !pstDef->on_cycle)     return ESP_ERR_INVALID_ARG;
    if (pstDef->period_ms == 0 || pstDef->stack_size == 0) return ESP_ERR_INVALID_ARG;
    if (!s_hLock)                                          return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    tm_slot_t *pstSlot = &s_astSlots[ulId];
    if (pstSlot->bUsed) {
        xSemaphoreGive(s_hLock);
        return ESP_ERR_INVALID_STATE;
    }
    memset(pstSlot, 0, sizeof(*pstSlot));

    pstSlot->hFinished = xSemaphoreCreateBinary();
    if (!pstSlot->hFinished) {
        xSemaphoreGive(s_hLock);
        return ESP_ERR_NO_MEM;
    }

    pstSlot->bUsed         = true;
    pstSlot->pfnStart      = pstDef->on_start;
    pstSlot->pfnCycle      = pstDef->on_cycle;
    pstSlot->pfnStop       = pstDef->on_stop;
    pstSlot->pvUserArg     = pstDef->user_arg;
    pstSlot->ulPeriodMs    = pstDef->period_ms;
    pstSlot->xPeriodTicks  = pdMS_TO_TICKS(pstDef->period_ms);
    if (pstSlot->xPeriodTicks == 0) pstSlot->xPeriodTicks = 1;
    pstSlot->ulMaxRuntimeMs = pstDef->max_runtime_ms;
    pstSlot->ulStackSize   = pstDef->stack_size;
    pstSlot->uxPriority    = pstDef->priority;
    pstSlot->xCoreId       = pstDef->core_id;
    pstSlot->bTwdt         = pstDef->twdt_subscribe;
    pstSlot->eState        = TM_STATE_REGISTERED;
    strlcpy(pstSlot->strName, pstDef->name, sizeof(pstSlot->strName));

    xSemaphoreGive(s_hLock);
    return ESP_OK;
}

/* tm_start — create the FreeRTOS task for a registered, not yet running slot.
 *
 * Drains a stale hFinished token (restart after tm_stop), clears the stop flag and
 * creates the wrapper task pinned to the configured core. ESP_ERR_INVALID_STATE if
 * unregistered or already running, ESP_ERR_NO_MEM if creation fails (slot -> STOPPED).
 * The wrapper itself sets RUNNING. Logging happens after releasing the lock.
 * Called by: tm_start_all
 * Calls: xTaskCreatePinnedToCore(tm_task_wrapper)
 */
esp_err_t tm_start(tm_task_id_t ulId)
{
    if (!id_valid(ulId)) return ESP_ERR_INVALID_ARG;
    if (!s_hLock)        return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    tm_slot_t *pstSlot = &s_astSlots[ulId];
    if (!pstSlot->bUsed || pstSlot->hTask) {
        xSemaphoreGive(s_hLock);
        return ESP_ERR_INVALID_STATE;
    }
    pstSlot->bStopRequested = false;
    while (xSemaphoreTake(pstSlot->hFinished, 0) == pdTRUE) { /* drain */ }

    BaseType_t xOk = xTaskCreatePinnedToCore(tm_task_wrapper, pstSlot->strName,
                                             pstSlot->ulStackSize,
                                             (void *)(uintptr_t)ulId,
                                             pstSlot->uxPriority,
                                             &pstSlot->hTask, pstSlot->xCoreId);
    if (xOk != pdPASS) {
        pstSlot->hTask = NULL;
        pstSlot->eState = TM_STATE_STOPPED;
        xSemaphoreGive(s_hLock);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_hLock);
    ESP_LOGI(TAG, "task '%s' started (period %u ms)", pstSlot->strName,
             (unsigned)pstSlot->ulPeriodMs);
    return ESP_OK;
}

/* tm_stop — request a cooperative stop and wait up to xTimeout for the exit.
 *
 * Sets STOPPING + bStopRequested, notifies the task (currently a no-op for the
 * wrapper, which polls the flag each period) and waits on hFinished. ESP_OK when
 * the task was not running; ESP_ERR_TIMEOUT if it did not finish in time (the task
 * keeps stopping on its own — the slot then stays STOPPING until it exits).
 * Not used by the firmware at runtime (all tasks run for the whole uptime).
 * Called by: tm_stop_all
 */
esp_err_t tm_stop(tm_task_id_t ulId, TickType_t xTimeout)
{
    if (!id_valid(ulId)) return ESP_ERR_INVALID_ARG;
    if (!s_hLock)        return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_hLock, portMAX_DELAY);
    tm_slot_t *pstSlot = &s_astSlots[ulId];
    if (!pstSlot->bUsed) {
        xSemaphoreGive(s_hLock);
        return ESP_ERR_INVALID_STATE;
    }
    if (!pstSlot->hTask) {
        xSemaphoreGive(s_hLock);
        return ESP_OK;
    }
    pstSlot->eState = TM_STATE_STOPPING;
    pstSlot->bStopRequested = true;
    TaskHandle_t hTask = pstSlot->hTask;
    SemaphoreHandle_t hFinished = pstSlot->hFinished;
    xSemaphoreGive(s_hLock);

    xTaskNotify(hTask, 0, eNoAction);
    if (xSemaphoreTake(hFinished, xTimeout) != pdTRUE) return ESP_ERR_TIMEOUT;
    return ESP_OK;
}

/* tm_start_all — start every registered slot in id order; stops at the first error.
 *
 * start_all/stop_all iterate over the REGISTERED slots (the project table
 * defines which IDs exist; unused slots are skipped).
 * Called by: main_init (main.c), after task_com_start/local_server_init
 * Calls: tm_start
 */
esp_err_t tm_start_all(void)
{
    for (tm_task_id_t id = 0; id < TASK_MANAGER_MAX_TASKS; id++) {
        if (!s_astSlots[id].bUsed) continue;
        esp_err_t err = tm_start(id);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

/* tm_stop_all — stop every registered slot sequentially (timeout per task).
 *
 * Unused at runtime; API counterpart of tm_start_all.
 * Calls: tm_stop
 */
esp_err_t tm_stop_all(TickType_t xTimeoutPerTask)
{
    for (tm_task_id_t id = 0; id < TASK_MANAGER_MAX_TASKS; id++) {
        if (!s_astSlots[id].bUsed) continue;
        esp_err_t err = tm_stop(id, xTimeoutPerTask);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

/* tm_should_stop — for long on_cycle bodies: true once a stop was requested
 * (or on an invalid ctx). Lets a cycle bail out early instead of finishing.
 *
 * Called by: application callbacks (none of the current project tasks use it)
 */
bool tm_should_stop(tm_task_ctx_t *pstCtx)
{
    if (!pstCtx || !id_valid(pstCtx->ulId)) return true;
    return s_astSlots[pstCtx->ulId].bStopRequested;
}

/* tm_get_arg — the user_arg from the task definition (NULL-safe). */
void *tm_get_arg(tm_task_ctx_t *pstCtx) { return pstCtx ? pstCtx->pvUserArg : NULL; }

/* tm_get_id — slot id of the running callback; TASK_MANAGER_MAX_TASKS if ctx is NULL. */
tm_task_id_t tm_get_id(tm_task_ctx_t *pstCtx)
{
    return pstCtx ? pstCtx->ulId : (tm_task_id_t)TASK_MANAGER_MAX_TASKS;
}

/* tm_get_handle — diagnosis-only task handle (may be NULL / turn NULL on stop).
 *
 * Unlocked read; see the CONTRACT note in task_manager.h.
 */
TaskHandle_t tm_get_handle(tm_task_id_t ulId)
{
    return id_valid(ulId) ? s_astSlots[ulId].hTask : NULL;
}

/* tm_get_state — lifecycle state of a slot (TM_STATE_UNUSED for bad ids). */
tm_task_state_t tm_get_state(tm_task_id_t ulId)
{
    return id_valid(ulId) ? s_astSlots[ulId].eState : TM_STATE_UNUSED;
}

/* tm_get_last_cycle_ms — runtime of the slot's most recent on_cycle (0 if none). */
uint32_t tm_get_last_cycle_ms(tm_task_id_t ulId)
{
    return id_valid(ulId) ? s_astSlots[ulId].ulLastCycleMs : 0;
}

/* tm_get_stack_watermark — free stack words of the slot's task (0 if not running).
 *
 * Called by: main_monitor_cycle (main.c) -> DP System_Min_Stack_Free (minimum
 *            over all managed tasks)
 */
UBaseType_t tm_get_stack_watermark(tm_task_id_t ulId)
{
    if (!id_valid(ulId) || !s_astSlots[ulId].hTask) return 0;
    return uxTaskGetStackHighWaterMark(s_astSlots[ulId].hTask);
}
