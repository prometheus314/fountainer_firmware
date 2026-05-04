// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "esp_err.h"
#include "system_events.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =============================================================
 * event_manager — central, decoupling distribution layer for
 * system events (see EventManager_v1.md).
 *
 *   publish() -> validate -> COPY payload into queue
 *   dispatch task -> deliver to subscribed callbacks
 *
 * It manages NO tasks and replaces neither the synchronous DI
 * probes (power_mgmt providers, link_up) nor the data_store
 * observer. Callbacks must be short, deterministic and
 * non-blocking (delegate long work to the module's own task).
 * Payloads are copied on publish (no pointer-lifetime issues);
 * subscribers get read access only and copy what they keep.
 * ============================================================= */

#define EVENT_MANAGER_QUEUE_LENGTH        16   /* queued events (publish -> dispatch) */
#define EVENT_MANAGER_MAX_SUBSCRIBERS      8   /* callbacks per event type            */
#define EVENT_MANAGER_MAX_PAYLOAD_SIZE    64   /* bytes copied per event              */
#define EVENT_MANAGER_TASK_STACK_SIZE   4096   /* dispatch task stack (callbacks run here) */
#define EVENT_MANAGER_TASK_PRIORITY        5
#define EVENT_MANAGER_QUEUE_TIMEOUT_MS    10   /* publish wait before dropping        */

/* Subscriber callback: runs in the dispatch task; pvData is a read-only copy
 * (NULL when szSize == 0) valid only during the call. */
typedef void (*event_callback_t)(system_event_t eEvent,
                                 const void *pvData,
                                 size_t szSize);

/* Creates queue + mutex; idempotent. Before this, publish/subscribe fail. */
esp_err_t event_manager_init(void);

/* Creates the dispatch task. Call after init, early in main_init. */
esp_err_t event_manager_start(void);

/* Copy the payload into the queue (max 64 B); waits <= 10 ms, then drops
 * (ESP_ERR_TIMEOUT, counted). Safe from any task, also from callbacks. */
esp_err_t event_manager_publish(system_event_t eEvent,
                                const void *pvData,
                                size_t szSize);

/* ISR variant: no wait; yield via *pxHigherPrioWoken after the call. */
esp_err_t event_manager_publish_from_isr(system_event_t eEvent,
                                         const void *pvData,
                                         size_t szSize,
                                         BaseType_t *pxHigherPrioWoken);

/* Register (idempotent) / remove a callback for one event type.
 * ESP_ERR_NO_MEM when 8 subscribers are already registered. */
esp_err_t event_manager_subscribe(system_event_t eEvent, event_callback_t pfnCb);

esp_err_t event_manager_unsubscribe(system_event_t eEvent, event_callback_t pfnCb);

/* Dropped events (queue full) since boot — feeds System_Event_Drops. */
uint32_t event_manager_drops_get(void);

#ifdef __cplusplus
}
#endif
