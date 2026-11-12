// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for freertos/semphr.h (test/host only); implemented by the test. */
#pragma once

#include "freertos/FreeRTOS.h"

typedef struct mock_mutex *SemaphoreHandle_t;

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void);
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t m, TickType_t wait);
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t m);
void       vSemaphoreDelete(SemaphoreHandle_t m);
