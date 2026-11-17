// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: mutexes and binary semaphores as a token counter (0/1). A take
 * never blocks: without a token it returns pdFALSE and is counted — taking
 * a held mutex with portMAX_DELAY would hang the target, so it is counted
 * separately as a deadlock (tests assert that the counter stays 0).
 */
#pragma once
#include <stdlib.h>
#include "freertos/FreeRTOS.h"

typedef struct mock_sem {
    bool is_mutex;
    int  count;                  /* tokens: 0 or 1                           */
    int  takes, gives;
} *SemaphoreHandle_t;

static inline SemaphoreHandle_t mock_sem_create(bool is_mutex, int count)
{
    if (g_mock_rtos.sem_create_fail > 0) { g_mock_rtos.sem_create_fail--; return NULL; }
    SemaphoreHandle_t h = calloc(1, sizeof *h);
    if (h) { h->is_mutex = is_mutex; h->count = count; }
    return h;
}
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)  { return mock_sem_create(true, 1); }
static inline SemaphoreHandle_t xSemaphoreCreateBinary(void) { return mock_sem_create(false, 0); }

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t ticks)
{
    if (!h) return pdFALSE;
    h->takes++;
    if (h->count > 0) { h->count--; return pdTRUE; }
    g_mock_rtos.sem_would_block++;
    if (h->is_mutex && ticks == portMAX_DELAY) g_mock_rtos.mutex_deadlocks++;
    return pdFALSE;
}
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    if (!h) return pdFALSE;
    h->gives++;
    h->count = 1;
    return pdTRUE;
}
static inline void vSemaphoreDelete(SemaphoreHandle_t h) { free(h); }
