// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: controllable clock (as ../mocks/esp_timer.h) plus the software
 * timer API. The timer functions are defined by the test that needs them.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

extern int64_t g_mock_time_us;
static inline int64_t esp_timer_get_time(void) { return g_mock_time_us; }

typedef struct mock_esp_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *arg);
typedef struct {
    esp_timer_cb_t callback;
    void          *arg;
    const char    *name;
} esp_timer_create_args_t;

esp_err_t esp_timer_create(const esp_timer_create_args_t *pstArgs, esp_timer_handle_t *phOut);
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t ullTimeoutUs);
esp_err_t esp_timer_start_periodic(esp_timer_handle_t h, uint64_t ullPeriodUs);
esp_err_t esp_timer_stop(esp_timer_handle_t h);
bool      esp_timer_is_active(esp_timer_handle_t h);
