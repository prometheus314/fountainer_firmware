// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: controllable clock. The test defines g_mock_time_us and
 * advances it every cycle. */
#pragma once
#include <stdint.h>
extern int64_t g_mock_time_us;
static inline int64_t esp_timer_get_time(void) { return g_mock_time_us; }
