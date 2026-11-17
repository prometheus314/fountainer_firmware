// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: fixed-length FIFO queue with by-value items. Sending to a full
 * queue fails at once (the timeout is ignored). Receiving from an empty
 * queue returns pdFALSE; with portMAX_DELAY inside a task body it hands
 * control back to the test instead (the target would sleep there).
 */
#pragma once
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"

typedef struct mock_queue {
    size_t   item, cap, n, head;
    uint8_t *buf;
    unsigned sent, received, rejected;
} *QueueHandle_t;

static inline QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item)
{
    if (g_mock_rtos.queue_create_fail > 0) { g_mock_rtos.queue_create_fail--; return NULL; }
    QueueHandle_t q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->item = item; q->cap = len;
    q->buf = malloc((size_t)len * item);
    return q;
}
static inline void vQueueDelete(QueueHandle_t q)
{
    if (!q) return;
    g_mock_rtos.queue_deleted++;
    free(q->buf); free(q);
}
static inline BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    (void)ticks;
    if (q->n >= q->cap) { q->rejected++; return pdFALSE; }
    memcpy(q->buf + ((q->head + q->n) % q->cap) * q->item, item, q->item);
    q->n++; q->sent++;
    return pdTRUE;
}
static inline BaseType_t xQueueSendFromISR(QueueHandle_t q, const void *item, BaseType_t *woken)
{
    if (woken) *woken = pdFALSE;
    return xQueueSend(q, item, 0);
}
static inline BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks)
{
    if (q->n == 0) {
        if (ticks == portMAX_DELAY) mock_task_leave();
        return pdFALSE;
    }
    memcpy(out, q->buf + q->head * q->item, q->item);
    q->head = (q->head + 1) % q->cap;
    q->n--; q->received++;
    return pdTRUE;
}
static inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return (UBaseType_t)q->n; }
