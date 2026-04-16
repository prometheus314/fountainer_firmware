// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "data_store.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* =============================================================
 * data_store.c — LEGACY scaled-integer value store.
 *
 * Historical predecessor of the datapoints component (dp_list.def /
 * DP_REF). Today it only mirrors a handful of measurements
 * (DATA_PRESSURE from pump_task, DATA_TEMPERATURE/_HUMIDITY/
 * _ESP_INTERNAL_TEMP from task_measure) for measure_debug_dump().
 * The observer table, the u32 API and the logging config key were
 * removed on 10.11.2026 (no callers anywhere in src/ or test/).
 *
 * Data model: one entry_t per data_key_t — a raw int32 plus the
 * scale factor from k_aflScale (value = raw * scale). All accessors
 * take s_hMtx.
 * Upstream: main (init), pump_task, task_measure. Downstream: debug.
 * ============================================================= */

#define TAG "data"

/* One stored value: slRaw = value / flScale (rounded); flScale = engineering
 * units per raw LSB (from k_aflScale). */
typedef struct {
    int32_t slRaw;
    float   flScale;
} entry_t;

/* Default scaling per key (0.1 => stored in tenths, etc.). */
static const float k_aflScale[DATA_KEY_COUNT] = {
    [DATA_TEMPERATURE]       = 0.1f,
    [DATA_HUMIDITY]          = 0.1f,
    [DATA_PRESSURE]          = 0.001f,  /* stored in milli-bar */
    [DATA_ESP_INTERNAL_TEMP] = 0.1f,
};

/* s_astEntries: the values; s_hMtx: guards them — NULL before
 * data_store_init(), which makes every getter/setter fail. */
static entry_t           s_astEntries[DATA_KEY_COUNT];
static SemaphoreHandle_t s_hMtx;

/* data_store_init — create the mutex and reset all entries to 0 with their scale.
 *
 * Must run before any setter/getter (they return false while s_hMtx is NULL).
 * Returns false only if the mutex cannot be created.
 * Called by: main_init (INIT_STEP, src/main/main.c)
 * Related: k_aflScale, s_astEntries
 */
bool data_store_init(void)
{
    s_hMtx = xSemaphoreCreateMutex();
    if (!s_hMtx) return false;
    for (int i = 0; i < DATA_KEY_COUNT; ++i) {
        s_astEntries[i].slRaw   = 0;
        s_astEntries[i].flScale = k_aflScale[i] != 0.0f ? k_aflScale[i] : 1.0f;
    }
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "init");
    return true;
}

/* data_store_float_set — store a float, rounded to the key's scale (e.g. mbar).
 *
 * Returns false for an unknown key or before init. Note: the scale is read
 * without the mutex (it is constant after init, so this is safe). No log line
 * per call — the callers run at 5 Hz / in the pump cycle.
 * Called by: pump_task_cycle (DATA_PRESSURE), measure_task_cycle
 *            (DATA_ESP_INTERNAL_TEMP, DATA_TEMPERATURE, DATA_HUMIDITY)
 * Related: DATA_FLOAT_TO_RAW, data_store_float_get
 */
bool data_store_float_set(data_key_t eKey, float flValue)
{
    if (eKey >= DATA_KEY_COUNT || !s_hMtx) return false;
    int32_t slRaw = DATA_FLOAT_TO_RAW(flValue, s_astEntries[eKey].flScale);
    xSemaphoreTake(s_hMtx, portMAX_DELAY);
    s_astEntries[eKey].slRaw = slRaw;
    xSemaphoreGive(s_hMtx);
    return true;
}

/* data_store_float_get — read a value back in engineering units.
 *
 * Takes the mutex for the read. Returns false for an unknown key, NULL output
 * or before init.
 * Called by: measure_debug_dump (src/device/task_measure.c)
 * Related: DATA_RAW_TO_FLOAT, data_store_float_set
 */
bool data_store_float_get(data_key_t eKey, float *pflOut)
{
    if (eKey >= DATA_KEY_COUNT || !pflOut || !s_hMtx) return false;
    xSemaphoreTake(s_hMtx, portMAX_DELAY);
    *pflOut = DATA_RAW_TO_FLOAT(s_astEntries[eKey].slRaw, s_astEntries[eKey].flScale);
    xSemaphoreGive(s_hMtx);
    return true;
}
