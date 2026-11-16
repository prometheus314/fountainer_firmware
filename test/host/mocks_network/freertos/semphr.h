// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: counting model of FreeRTOS semaphores for single-threaded
 * tests (replaces the pthread-based mock of the shared mocks/ directory for
 * the network tests). A take without a token returns pdFALSE; with
 * portMAX_DELAY it would block forever on the target, so the mock aborts the
 * test with a message instead (a deadlock must never pass silently). */
#pragma once
#include "freertos/FreeRTOS.h"

typedef struct mock_sem *SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
SemaphoreHandle_t xSemaphoreCreateCounting(unsigned max, unsigned initial);
BaseType_t        xSemaphoreTake(SemaphoreHandle_t h, TickType_t ticks);
BaseType_t        xSemaphoreGive(SemaphoreHandle_t h);
int               mock_sem_count(SemaphoreHandle_t h);
