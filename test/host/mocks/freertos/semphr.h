// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: der DP-Mutex wird durch eine ECHTE pthread-Mutex ersetzt,
 * damit der Konkurrenz-Stresstest (test_datapoints.c) reale Serialisierung
 * prueft — kein No-op. */
#pragma once
#include <pthread.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"

typedef pthread_mutex_t *SemaphoreHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    pthread_mutex_t *m = malloc(sizeof *m);
    if (m) pthread_mutex_init(m, NULL);
    return m;
}
static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t t)
{
    (void)t;
    return (h && pthread_mutex_lock(h) == 0) ? pdTRUE : pdFALSE;
}
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    return (h && pthread_mutex_unlock(h) == 0) ? pdTRUE : pdFALSE;
}
