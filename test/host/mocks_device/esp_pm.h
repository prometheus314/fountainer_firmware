// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: power management (DFS configuration + PM locks). Defined by the
 * test, which counts acquire/release and can make each call fail.
 */
#pragma once
#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    int  max_freq_mhz;
    int  min_freq_mhz;
    bool light_sleep_enable;
} esp_pm_config_t;

typedef enum { ESP_PM_CPU_FREQ_MAX, ESP_PM_APB_FREQ_MAX, ESP_PM_NO_LIGHT_SLEEP } esp_pm_lock_type_t;
typedef struct mock_pm_lock *esp_pm_lock_handle_t;

esp_err_t esp_pm_configure(const void *pvConfig);
esp_err_t esp_pm_lock_create(esp_pm_lock_type_t eType, int iArg, const char *pcName,
                             esp_pm_lock_handle_t *phOut);
esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t h);
esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t h);
esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t h);
