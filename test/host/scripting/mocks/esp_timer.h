// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock (scripting): controllable clock that advances by
 * g_mock_time_step_us on EVERY read - this lets an endless loop trigger the
 * engine's exec timeout (Duktape polls the clock from its interrupt
 * counter). Step 0 = clock stands still. */
#pragma once
#include <stdint.h>
extern int64_t g_mock_time_us;
extern int64_t g_mock_time_step_us;
int64_t esp_timer_get_time(void);
