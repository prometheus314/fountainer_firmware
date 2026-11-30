// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/task_measure.c (slow sensor) with the real
 * datapoint store and the real data_store: chip temperature mirror into
 * System_Temperature and the data_store, value kept on a failed read, the
 * console line with pressure and chip temperature and the one-shot test hang.
 */
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "task_measure.h"
#include "hal.h"
#include "data_store.h"
#include "datapoints.h"
#include "logging.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 1000000;

static struct {
    bool bTempOk; float flChip; int slTempReads;
    int slDelays; TickType_t xLastDelay;
    int slLogs; char acLog[200];
} m;

bool hal_internal_temp_read(float *p) { m.slTempReads++; if (m.bTempOk) *p = m.flChip; return m.bTempOk; }

TickType_t xTaskGetTickCount(void) { return 0; }
void vTaskDelay(TickType_t t) { m.slDelays++; m.xLastDelay = t; }
BaseType_t xTaskCreate(TaskFunction_t f, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *h)
{ (void)f; (void)n; (void)s; (void)a; (void)p; (void)h; return pdPASS; }

bool logging_is_enabled_fast(log_level_t l) { (void)l; return true; }
bool logging_emit(log_level_t l, uint8_t mod, uint16_t ev, const int32_t *args, uint8_t argc, const char *txt)
{ (void)l; (void)mod; (void)ev; (void)args; (void)argc; (void)txt; return true; }
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line;
    m.slLogs++;
    va_list ap; va_start(ap, fmt); vsnprintf(m.acLog, sizeof m.acLog, fmt, ap); va_end(ap);
}

static float ds(data_key_t k) { float f = -99.0f; data_store_float_get(k, &f); return f; }

int main(void)
{
    dp_init(NULL);
    data_store_init();
    m.bTempOk = true; m.flChip = 41.5f;
    data_store_float_set(DATA_PRESSURE, 2.75f);

    TCHECK(measure_task_start(NULL) == ESP_OK, "task start hook");
    TCHECK(measure_task_cycle(NULL) == ESP_OK, "cycle returns ESP_OK");
    TCHECK(m.slTempReads == 1, "one chip temperature read per cycle");
    TCHECK(DP_REF(System_Temperature) == 41.5f && fabsf(ds(DATA_ESP_INTERNAL_TEMP) - 41.5f) < 1e-4f,
           "chip temperature -> System_Temperature + data_store");
    TCHECK(strstr(m.acLog, "2.75 bar") && strstr(m.acLog, "41.5 C"), "console dump shows the values: %s", m.acLog);

    /* chip sensor failing: datapoint and data_store keep the last value */
    m.bTempOk = false;
    measure_task_cycle(NULL);
    TCHECK(DP_REF(System_Temperature) == 41.5f && fabsf(ds(DATA_ESP_INTERNAL_TEMP) - 41.5f) < 1e-4f,
           "chip read failed: value unchanged");
    TCHECK(strstr(m.acLog, "Sensoren") != NULL, "cycle still completes with a failing sensor");
    m.bTempOk = true; m.flChip = -3.5f;
    measure_task_cycle(NULL);
    TCHECK(DP_REF(System_Temperature) == -3.5f && fabsf(ds(DATA_ESP_INTERNAL_TEMP) + 3.5f) < 1e-4f,
           "chip read ok again: negative value mirrored");

    /* the dump follows the pressure written by the pump task */
    data_store_float_set(DATA_PRESSURE, 0.0f);
    measure_task_cycle(NULL);
    TCHECK(strstr(m.acLog, "0.00 bar") != NULL, "dump follows the stored pressure: %s", m.acLog);

    /* test hang: one-shot, consumed by exactly one cycle */
    task_measure_test_block_set(20);
    measure_task_cycle(NULL);
    TCHECK(m.slDelays == 1 && m.xLastDelay == pdMS_TO_TICKS(20000), "test block: one 20-s delay");
    measure_task_cycle(NULL);
    TCHECK(m.slDelays == 1, "test block is one-shot");
    task_measure_test_block_set(0);
    measure_task_cycle(NULL);
    TCHECK(m.slDelays == 1, "block of 0 s does nothing");

    TCHECK(measure_task_stop(NULL) == ESP_OK, "task stop hook");
    return tcheck_summary("task_measure");
}
