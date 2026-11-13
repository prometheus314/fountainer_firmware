// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: task creation/delay/tick count. The functions are DECLARED here
 * and defined by the test that needs them (it records the calls).
 */
#pragma once
#include "freertos/FreeRTOS.h"
#include "../../mocks/freertos/task.h"

typedef void (*TaskFunction_t)(void *);

BaseType_t xTaskCreate(TaskFunction_t pfnTask, const char *pcName, uint32_t ulStack,
                       void *pvArg, UBaseType_t uxPrio, TaskHandle_t *phTask);
void       vTaskDelay(TickType_t xTicks);
TickType_t xTaskGetTickCount(void);
