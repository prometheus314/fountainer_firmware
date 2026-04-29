// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: steuerbare Uhr. Der Test definiert g_mock_time_us und
 * schiebt sie je Zyklus weiter. */
#pragma once
#include <stdint.h>
extern int64_t g_mock_time_us;
static inline int64_t esp_timer_get_time(void) { return g_mock_time_us; }
