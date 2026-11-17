// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: controllable clock. g_mock_time_us is defined in
 * mocks_components.c; the tests (and the task mock's delay functions)
 * advance it.
 */
#pragma once
#include <stdint.h>

extern int64_t g_mock_time_us;
static inline int64_t esp_timer_get_time(void) { return g_mock_time_us; }
