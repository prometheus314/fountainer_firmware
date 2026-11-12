// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for freertos/queue.h (test/host only); implemented by the test. */
#pragma once

#include "freertos/FreeRTOS.h"

typedef struct mock_queue *QueueHandle_t;

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size);
BaseType_t    xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t    xQueueReceive(QueueHandle_t q, void *item, TickType_t wait);
void          vQueueDelete(QueueHandle_t q);
