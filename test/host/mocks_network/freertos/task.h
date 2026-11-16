// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: tasks are not scheduled. xTaskCreate records entry point
 * and argument; the test runs the body with mock_task_run() (mock_net.h).
 * vTaskDelete(NULL) ends that run. */
#pragma once
#include "../../mocks/freertos/task.h"

#ifndef pdPASS
#define pdPASS 1
#endif
#define tskNO_AFFINITY 0x7fffffff

typedef void (*TaskFunction_t)(void *);

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out);
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                   void *arg, UBaseType_t prio, TaskHandle_t *out, int core);
void       vTaskDelete(TaskHandle_t h);
void       vTaskDelay(TickType_t ticks);
