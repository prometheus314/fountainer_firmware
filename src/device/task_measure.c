// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "task_measure.h"
#include "hal.h"
#include "data_store.h"
#include "datapoints.h"
#include "logging.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "measure"

/* The pressure path (5 Hz), the pump state machine tick and the pressure
 * alerts live in pump_task.c — this task keeps the SLOW sensor: the chip
 * temperature (5 s). */

/* measure_debug_dump — console line with the latest pressure/chip values.
 *
 * Diagnostic output: prints the current values of the connected hardware
 * (ADS1115 pressure, internal ESP sensor) in one line. Reads the latest state
 * from the data_store (momentary output). Emitted every 5-s cycle at
 * DBG_LVL_LOW ("[L3][measure] Sensors - ...").
 * Called by: measure_task_cycle
 * Calls: data_store_float_get
 */
static void measure_debug_dump(void)
{
    float flBar = 0.0f, flEspTemp = 0.0f;
    data_store_float_get(DATA_PRESSURE,          &flBar);
    data_store_float_get(DATA_ESP_INTERNAL_TEMP, &flEspTemp);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "Sensors - pressure (ADS1115): %.2f bar | ESP internal: %.1f C",
            flBar, flEspTemp);
}

/* TEST ONLY (wd_fault): one-shot cycle block in seconds. */
static volatile uint32_t s_ulTestBlockS;

/* task_measure_test_block_set — arm a one-shot vTaskDelay in the next cycle.
 *
 * TEST ONLY: lets the WD_MEASURE channel (15-s deadline) and the TWDT be
 * exercised from a signed command. Written from the WS task, consumed by the
 * measure task (volatile flag, no further sync needed).
 * Called by: command_execute (CMD_WD_FAULT, src/device/command.c)
 * Related: measure_task_cycle, WD_CH_MEASURE (src/main/watchdog_table.c)
 */
void task_measure_test_block_set(uint32_t ulSeconds)
{
    s_ulTestBlockS = ulSeconds;
}

/* measure_task_start — task_manager on_start hook (log line only).
 *
 * Called by: task_manager (TM_TASK_MEASURE on_start, src/main/task_table.c)
 */
esp_err_t measure_task_start(tm_task_ctx_t *pstCtx)
{
    (void)pstCtx;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "task started");
    return ESP_OK;
}

/* measure_task_cycle — one 5-s slow-sensor cycle.
 *
 * The loop, timing and stop handling are owned by the task_manager component
 * (TM_TASK_MEASURE in src/main/task_table.c). Steps: optional injected test
 * hang (wd_fault); chip temperature -> data_store + System_Temperature (a
 * failed read keeps the previous value); the console dump. Always returns
 * ESP_OK — the task_table wrapper feeds WD_CH_MEASURE after each completed
 * cycle. System-level metrics (RSSI, flash, CPU load, uptime, heap) live in
 * the main monitor task.
 * Called by: task_manager via task_table.c (TM_TASK_MEASURE, 5000 ms)
 * Calls: hal_internal_temp_read, data_store_float_set, measure_debug_dump
 * Related: DP_REF(System_Temperature), WD_CH_MEASURE
 */
esp_err_t measure_task_cycle(tm_task_ctx_t *pstCtx)
{
    (void)pstCtx;
    if (s_ulTestBlockS) {                       /* injected test hang */
        uint32_t ulS = s_ulTestBlockS;
        s_ulTestBlockS = 0;
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "TEST: measure cycle blocking for %u s", (unsigned)ulS);
        vTaskDelay(pdMS_TO_TICKS(ulS * 1000));
    }

    float flEspTemp = 0.0f;
    if (hal_internal_temp_read(&flEspTemp)) {
        data_store_float_set(DATA_ESP_INTERNAL_TEMP, flEspTemp);
        /* Mirror system temperature (chip) into the datapoint store. */
        DP_REF(System_Temperature) = flEspTemp;
    }

    measure_debug_dump();   /* print momentary values of all devices */
    return ESP_OK;
}

/* measure_task_stop — task_manager on_stop hook (log line only).
 *
 * Called by: task_manager on a cooperative tm_stop (not used at runtime today)
 */
esp_err_t measure_task_stop(tm_task_ctx_t *pstCtx)
{
    (void)pstCtx;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "task stopped");
    return ESP_OK;
}
