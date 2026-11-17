// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: ESP-IDF task watchdog as call counters (g_mock_rtos).
 */
#pragma once
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static inline esp_err_t esp_task_wdt_add(TaskHandle_t h)    { (void)h; g_mock_rtos.twdt_add++;    return ESP_OK; }
static inline esp_err_t esp_task_wdt_reset(void)            { g_mock_rtos.twdt_reset++;           return ESP_OK; }
static inline esp_err_t esp_task_wdt_delete(TaskHandle_t h) { (void)h; g_mock_rtos.twdt_delete++; return ESP_OK; }
