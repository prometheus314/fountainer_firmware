// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: controllable clock (shared mock) plus one-shot timers that
 * are only recorded; the test fires the callback itself (mock_net.h). */
#pragma once
#include "../mocks/esp_timer.h"
#include "esp_err.h"

typedef void (*esp_timer_cb_t)(void *arg);
typedef struct {
    esp_timer_cb_t callback;
    void          *arg;
    const char    *name;
} esp_timer_create_args_t;
typedef struct mock_esp_timer *esp_timer_handle_t;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t timeout_us);
esp_err_t esp_timer_stop(esp_timer_handle_t h);
