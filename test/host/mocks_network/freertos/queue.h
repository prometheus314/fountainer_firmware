// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: fixed-size FIFO. xQueueReceive on an empty queue returns
 * pdFALSE while the idle budget lasts (g_mn.queue_idle_budget), then ends the
 * running mock task so an endless consumer loop returns to the test. */
#pragma once
#include "freertos/FreeRTOS.h"

typedef struct mock_queue *QueueHandle_t;

QueueHandle_t xQueueCreate(unsigned depth, unsigned item_size);
BaseType_t    xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t    xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks);
int           mock_queue_len(QueueHandle_t q);
