// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include "esp_err.h"
#include "task_manager.h"

/* =============================================================
 * task_measure module — slow DEVICE sensing, run as callbacks
 * under the task_manager component (TM_TASK_MEASURE in
 * src/main/task_table.c; loop/timing/stop live there).
 *   - every cycle (5 s): chip temperature -> System_Temperature,
 *     console line with the momentary values
 * The pressure path and the pump state machine run in pump_task
 * (200 ms). Writes into data_store/datapoints.
 * ============================================================= */

/* Cycle period (task_table.c registers TM_TASK_MEASURE with it). */
#define MEASURE_PERIOD_MS            5000

/* task_manager callback triple (on_start / on_cycle / on_stop); the cycle
 * always returns ESP_OK and feeds WD_CH_MEASURE via the task_table wrapper. */
esp_err_t measure_task_start(tm_task_ctx_t *pstCtx);
esp_err_t measure_task_cycle(tm_task_ctx_t *pstCtx);
esp_err_t measure_task_stop(tm_task_ctx_t *pstCtx);

/* TEST ONLY (wd_fault command): block the NEXT cycle for ulSeconds — lets
 * the WD_MEASURE channel and the TWDT fallback be exercised on demand. */
void task_measure_test_block_set(uint32_t ulSeconds);
