// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for freertos/task.h (test/host only); implemented by the test. */
#pragma once

#include "freertos/FreeRTOS.h"

typedef struct mock_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *arg);

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out);
void       vTaskDelete(TaskHandle_t t);
void       vTaskDelay(TickType_t ticks);
