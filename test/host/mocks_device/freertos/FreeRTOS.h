// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock for the device/core/main tests (run_device.sh): the base mock
 * from ../mocks plus spinlock critical sections (no-ops that count nesting),
 * the tick period and pdPASS. This directory is searched BEFORE ../mocks, so
 * the headers here extend the shared ones without changing them.
 */
#pragma once
#include <stddef.h>
#include "../../mocks/freertos/FreeRTOS.h"

#define pdPASS              1
#define portTICK_PERIOD_MS  10u
#undef  pdMS_TO_TICKS
#define pdMS_TO_TICKS(ms)   ((TickType_t)((ms) / portTICK_PERIOD_MS))

typedef struct { int dummy; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0 }

/* Nesting depth of the mock critical sections; a test asserts it is 0 at
 * rest and may inspect it from inside mocked driver calls. */
extern int g_mock_crit_depth;
#define portENTER_CRITICAL(mux)  do { (void)(mux); g_mock_crit_depth++; } while (0)
#define portEXIT_CRITICAL(mux)   do { (void)(mux); g_mock_crit_depth--; } while (0)
#define taskENTER_CRITICAL(mux)  portENTER_CRITICAL(mux)
#define taskEXIT_CRITICAL(mux)   portEXIT_CRITICAL(mux)
