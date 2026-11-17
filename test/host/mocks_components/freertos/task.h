// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: tasks are recorded, not scheduled. xTaskCreate* stores entry
 * point and parameters; the test runs a body explicitly with
 * mock_task_run(handle). The body returns to the test when it
 *   - returns or calls vTaskDelete(NULL),
 *   - would block forever (empty queue with portMAX_DELAY, vTaskSuspend), or
 *   - delays more often than g_mock_rtos.delay_budget allows (or the
 *     delay_hook returns false).
 * Delays advance the mock clock (esp_timer.h), so xTaskGetTickCount() and
 * esp_timer_get_time() stay consistent.
 */
#pragma once
#include "freertos/FreeRTOS.h"
#include "esp_timer.h"

typedef struct mock_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef enum { eNoAction = 0, eSetBits, eIncrement, eSetValueWithOverwrite } eNotifyAction;

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                   void *arg, UBaseType_t prio, TaskHandle_t *out,
                                   BaseType_t core);
/* Run a recorded task body until it leaves (see above). */
void mock_task_run(TaskHandle_t h);
/* Shared body of vTaskDelay / xTaskDelayUntil. */
void mock_task_delay(TickType_t ticks);
/* Find a recorded task by name (NULL if none). */
TaskHandle_t mock_task_find(const char *name);

static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack,
                                     void *arg, UBaseType_t prio, TaskHandle_t *out)
{
    return xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, tskNO_AFFINITY);
}
static inline TickType_t xTaskGetTickCount(void) { return (TickType_t)(g_mock_time_us / 1000); }
static inline void vTaskDelay(TickType_t ticks)  { mock_task_delay(ticks); }
static inline BaseType_t xTaskDelayUntil(TickType_t *last, TickType_t period)
{
    *last += period;
    mock_task_delay(period);
    return pdTRUE;
}
static inline void vTaskDelete(TaskHandle_t h)
{
    if (!h) h = g_mock_rtos.current;
    if (h) h->deleted = true;
    if (h == g_mock_rtos.current) mock_task_leave();
}
static inline void vTaskSuspend(TaskHandle_t h) { (void)h; mock_task_leave(); }
static inline UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t h)
{
    (void)h; return g_mock_rtos.stack_watermark;
}
static inline BaseType_t xTaskNotify(TaskHandle_t h, uint32_t v, eNotifyAction a)
{
    (void)v; (void)a; if (h) h->notifies++; return pdPASS;
}
static inline BaseType_t xTaskNotifyGive(TaskHandle_t h) { if (h) h->notifies++; return pdPASS; }
