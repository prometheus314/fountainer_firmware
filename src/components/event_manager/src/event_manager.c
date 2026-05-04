// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "event_manager.h"

#include <string.h>
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

/* event_manager.c — queue-backed publish/subscribe bus (see event_manager.h).
 *
 * Data flow: event_manager_publish() copies the payload into an event_message_t
 * and puts it on s_hQueue (16 deep); the "event_mgr" task (prio 5) pops one
 * message at a time and calls every subscriber of that event type. Subscriber
 * lists live in s_astSubs[] guarded by s_hSubMutex; callbacks are invoked WITHOUT
 * the mutex (from a copied list), so they may (un)subscribe. All project
 * subscribers (main.c glue, logging_bridge, link_quality, pump_task, local_server,
 * status LED, ...) therefore run in the event_mgr task — this is also why
 * EVT_MONITOR_TICK can serve as the WD_EVENT liveness probe.
 */
static const char *TAG = "event_mgr";

/* One queue item: event type + payload copy. */
typedef struct {
    system_event_t eType;
    uint8_t        aucData[EVENT_MANAGER_MAX_PAYLOAD_SIZE];   /* payload copy      */
    size_t         szSize;                                    /* 0 = no payload    */
} event_message_t;

/* Subscribers of one event type (fixed-size array, order = subscription order). */
typedef struct {
    event_callback_t apfnCb[EVENT_MANAGER_MAX_SUBSCRIBERS];
    uint8_t          ucCount;
} subscriber_list_t;

/* "Initialised" = s_hQueue && s_hSubMutex (both created in event_manager_init,
 * never destroyed) — there is no separate flag. */
static QueueHandle_t     s_hQueue;           /* event_message_t items              */
static SemaphoreHandle_t s_hSubMutex;        /* guards s_astSubs                   */
static TaskHandle_t      s_hTask;            /* dispatch task "event_mgr"          */
static subscriber_list_t s_astSubs[EVENT_MAX];   /* indexed by system_event_t      */
static uint32_t          s_ulDrops;          /* queue-full drops since boot */

/* event_valid — range check: EVENT_NONE < e < EVENT_MAX.
 *
 * Called by: dispatch, message_prepare, event_manager_subscribe/unsubscribe
 */
static bool event_valid(system_event_t eEvent)
{
    return eEvent > EVENT_NONE && eEvent < EVENT_MAX;
}

/* dispatch — deliver one dequeued message to all subscribers of its type.
 *
 * Deliver to the subscribers. The callback list is copied under the mutex,
 * the callbacks run WITHOUT it (a callback may subscribe/unsubscribe). Payload
 * pointer is NULL when szSize == 0. Runs in the event_mgr task. A callback that
 * blocks stalls the whole bus — and eventually the WD_EVENT channel (30 s).
 * Called by: process_one
 * Related: s_astSubs, s_hSubMutex, event_callback_t contract (short, non-blocking)
 */
static void dispatch(const event_message_t *pstMsg)
{
    event_callback_t apfnCopy[EVENT_MANAGER_MAX_SUBSCRIBERS];
    uint8_t ucCount = 0;

    if (!pstMsg || !event_valid(pstMsg->eType)) return;

    if (xSemaphoreTake(s_hSubMutex, portMAX_DELAY) == pdTRUE) {
        const subscriber_list_t *pstList = &s_astSubs[pstMsg->eType];
        ucCount = pstList->ucCount;
        for (uint8_t i = 0; i < ucCount; ++i) apfnCopy[i] = pstList->apfnCb[i];
        xSemaphoreGive(s_hSubMutex);
    }

    for (uint8_t i = 0; i < ucCount; ++i) {
        if (apfnCopy[i])
            apfnCopy[i](pstMsg->eType, pstMsg->szSize ? pstMsg->aucData : NULL,
                        pstMsg->szSize);
    }
}

/* process_one — pop one message (waiting up to ulTimeoutMs) and dispatch.
 *
 * false when the queue does not exist yet or nothing arrived in time. With
 * portMAX_DELAY (from the task) pdMS_TO_TICKS saturates to an effectively infinite
 * wait.
 * Called by: event_manager_task
 * Calls: xQueueReceive, dispatch
 */
static bool process_one(uint32_t ulTimeoutMs)
{
    event_message_t stMsg;
    if (!s_hQueue) return false;
    if (xQueueReceive(s_hQueue, &stMsg, pdMS_TO_TICKS(ulTimeoutMs)) != pdTRUE)
        return false;
    dispatch(&stMsg);
    return true;
}

/* event_manager_task — the dispatch task body: loop over process_one forever.
 *
 * Called by: FreeRTOS (created in event_manager_start, "event_mgr", prio 5, 4 KB)
 * Calls: process_one
 */
static void event_manager_task(void *pvArg)
{
    (void)pvArg;
    for (;;) (void)process_one(portMAX_DELAY);
}

/* event_manager_init — create queue + subscriber mutex (idempotent).
 *
 * ESP_ERR_NO_MEM if either object cannot be created (queue freed again). Must
 * precede any subscribe/publish; publishes before init return ESP_ERR_INVALID_STATE
 * and are lost (e.g. nothing is queued from logging_init_early).
 * Called by: main_init (main.c), right after dp_init/factory config
 * Related: event_manager_start (creates the task)
 */
esp_err_t event_manager_init(void)
{
    if (s_hQueue && s_hSubMutex) return ESP_OK;

    memset(s_astSubs, 0, sizeof(s_astSubs));

    s_hQueue = xQueueCreate(EVENT_MANAGER_QUEUE_LENGTH, sizeof(event_message_t));
    if (!s_hQueue) return ESP_ERR_NO_MEM;

    s_hSubMutex = xSemaphoreCreateMutex();
    if (!s_hSubMutex) {
        vQueueDelete(s_hQueue);
        s_hQueue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* event_manager_start — create the dispatch task (idempotent after init).
 *
 * Events published between init and start simply wait in the queue (up to 16).
 * Called by: main_init (main.c)
 * Calls: xTaskCreate (no core affinity)
 */
esp_err_t event_manager_start(void)
{
    if (!s_hQueue || !s_hSubMutex) return ESP_ERR_INVALID_STATE;
    if (s_hTask) return ESP_OK;

    if (xTaskCreate(event_manager_task, "event_mgr",
                    EVENT_MANAGER_TASK_STACK_SIZE, NULL,
                    EVENT_MANAGER_TASK_PRIORITY, &s_hTask) != pdPASS) {
        s_hTask = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* message_prepare — validate arguments and build the queue item (payload copied).
 *
 * Fill + validate a message (shared by the task- and ISR-publish paths).
 * Errors: INVALID_STATE before init, INVALID_ARG for an out-of-range event or a
 * NULL payload with size > 0, INVALID_SIZE above EVENT_MANAGER_MAX_PAYLOAD_SIZE (64 B).
 * Called by: event_manager_publish, event_manager_publish_from_isr
 * Calls: event_valid
 */
static esp_err_t message_prepare(event_message_t *pstMsg, system_event_t eEvent,
                                 const void *pvData, size_t szSize)
{
    if (!s_hQueue || !s_hSubMutex)        return ESP_ERR_INVALID_STATE;
    if (!event_valid(eEvent))             return ESP_ERR_INVALID_ARG;
    if (szSize > EVENT_MANAGER_MAX_PAYLOAD_SIZE) return ESP_ERR_INVALID_SIZE;
    if (szSize > 0 && !pvData)            return ESP_ERR_INVALID_ARG;

    memset(pstMsg, 0, sizeof(*pstMsg));
    pstMsg->eType = eEvent;
    pstMsg->szSize = szSize;
    if (szSize) memcpy(pstMsg->aucData, pvData, szSize);
    return ESP_OK;
}

/* event_manager_publish — enqueue an event from task context (payload copied).
 *
 * Waits at most EVENT_MANAGER_QUEUE_TIMEOUT_MS (10 ms) for a free slot, then
 * counts the drop (s_ulDrops -> DP System_Event_Drops) and returns ESP_ERR_TIMEOUT.
 * Never blocks on subscribers. Callable from any task, including from inside a
 * subscriber callback (the dispatch task then re-enters the queue).
 * Called by: all publishers — main.c (boot/ready/tick/low memory), wlan_com.c,
 *            task_com.c (session), ota_task.c, pump_task.c, task_manager.c,
 *            app_watchdog.c, network_config.c, power_mgmt.c, link_quality.c
 * Calls: message_prepare, xQueueSend
 */
esp_err_t event_manager_publish(system_event_t eEvent,
                                const void *pvData, size_t szSize)
{
    event_message_t stMsg;
    esp_err_t e = message_prepare(&stMsg, eEvent, pvData, szSize);
    if (e != ESP_OK) return e;

    if (xQueueSend(s_hQueue, &stMsg,
                   pdMS_TO_TICKS(EVENT_MANAGER_QUEUE_TIMEOUT_MS)) != pdTRUE) {
        s_ulDrops++;
        ESP_LOGW(TAG, "queue full, event=%d dropped", (int)eEvent);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* event_manager_publish_from_isr — ISR-safe variant (xQueueSendFromISR, no wait).
 *
 * Caller must do portYIELD_FROM_ISR(*pxHigherPrioWoken) afterwards. Drops are
 * counted but not logged (no logging in ISR). Currently no firmware ISR uses it
 * (kept for drivers that need it).
 * Calls: message_prepare, xQueueSendFromISR
 */
esp_err_t event_manager_publish_from_isr(system_event_t eEvent,
                                         const void *pvData, size_t szSize,
                                         BaseType_t *pxHigherPrioWoken)
{
    event_message_t stMsg;
    esp_err_t e = message_prepare(&stMsg, eEvent, pvData, szSize);
    if (e != ESP_OK) return e;

    if (xQueueSendFromISR(s_hQueue, &stMsg, pxHigherPrioWoken) != pdTRUE) {
        s_ulDrops++;
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* event_manager_subscribe — register a callback for one event type.
 *
 * Idempotent (same callback twice -> ESP_OK, no duplicate delivery). ESP_ERR_NO_MEM
 * when the 8-entry list is full — EVT_SESSION_READY has the most subscribers
 * (main glue x3, link_quality, logging_bridge, local_server, ...); check the count
 * when adding more. Thread-safe (mutex); may be called from a callback.
 * Called by: main_init (main.c), logging_bridge_subscribe_events, link_quality_init,
 *            pump_task_init, local_server_init, canopen_init (EVT_PUMP_FAULT*)
 */
esp_err_t event_manager_subscribe(system_event_t eEvent, event_callback_t pfnCb)
{
    if (!s_hQueue || !s_hSubMutex)     return ESP_ERR_INVALID_STATE;
    if (!event_valid(eEvent) || !pfnCb) return ESP_ERR_INVALID_ARG;

    esp_err_t e = ESP_OK;
    xSemaphoreTake(s_hSubMutex, portMAX_DELAY);
    subscriber_list_t *pstList = &s_astSubs[eEvent];

    for (uint8_t i = 0; i < pstList->ucCount; ++i) {
        if (pstList->apfnCb[i] == pfnCb) {         /* already subscribed */
            xSemaphoreGive(s_hSubMutex);
            return ESP_OK;
        }
    }
    if (pstList->ucCount >= EVENT_MANAGER_MAX_SUBSCRIBERS) {
        e = ESP_ERR_NO_MEM;
    } else {
        pstList->apfnCb[pstList->ucCount++] = pfnCb;
    }
    xSemaphoreGive(s_hSubMutex);
    return e;
}

/* event_manager_unsubscribe — remove a callback (compacts the list, keeps order).
 *
 * ESP_ERR_NOT_FOUND when it was not subscribed. A dispatch already in flight still
 * calls the callback once (it works on a copied list). Unused by the firmware today.
 */
esp_err_t event_manager_unsubscribe(system_event_t eEvent, event_callback_t pfnCb)
{
    if (!s_hQueue || !s_hSubMutex)     return ESP_ERR_INVALID_STATE;
    if (!event_valid(eEvent) || !pfnCb) return ESP_ERR_INVALID_ARG;

    esp_err_t e = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s_hSubMutex, portMAX_DELAY);
    subscriber_list_t *pstList = &s_astSubs[eEvent];

    for (uint8_t i = 0; i < pstList->ucCount; ++i) {
        if (pstList->apfnCb[i] == pfnCb) {
            for (uint8_t j = i; j + 1 < pstList->ucCount; ++j)
                pstList->apfnCb[j] = pstList->apfnCb[j + 1];
            pstList->apfnCb[--pstList->ucCount] = NULL;
            e = ESP_OK;
            break;
        }
    }
    xSemaphoreGive(s_hSubMutex);
    return e;
}

/* event_manager_drops_get — queue-full drops since boot (should stay 0).
 *
 * Called by: main_monitor_cycle (main.c) -> DP System_Event_Drops
 */
uint32_t event_manager_drops_get(void) { return s_ulDrops; }
