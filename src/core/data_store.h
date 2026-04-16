// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include <stdint.h>

/* =============================================================
 * data_modul (data_store) — legacy scaled-integer value store.
 *
 * Storage: each value is stored compactly as a scaled integer
 * (raw int32 + scale) in memory; the accessors convert to float.
 *
 * STATUS (2026): legacy module. The datapoints component (DP_REF /
 * dp_list.def) is the primary store; this one survives as a mirror of
 * four measurements for measure_debug_dump(). The observer mechanism,
 * the u32 API and the logging config key were removed on 10.11.2026
 * (no users). Thread-safe (internal mutex); every function returns
 * false before data_store_init().
 * ============================================================= */

/* Keys of the stored values; the per-key scale lives in data_store.c. */
typedef enum {
    DATA_TEMPERATURE = 0,    /* °C   (AM2302)            */
    DATA_HUMIDITY,           /* %rH  (AM2302)            */
    DATA_PRESSURE,           /* bar  (pressure sensor 0-5V) */
    DATA_ESP_INTERNAL_TEMP,  /* °C   (internal sensor)   */
    DATA_KEY_COUNT
} data_key_t;

/* Scaling macros: raw <-> real value (macro handles the conversion). */
#define DATA_RAW_TO_FLOAT(raw, scale)  ((float)(raw) * (float)(scale))
#define DATA_FLOAT_TO_RAW(val, scale)  \
    ((int32_t)((val) / (float)(scale) + ((val) >= 0.0f ? 0.5f : -0.5f)))

/* One-time init (main_init): creates the mutex and zeroes all entries.
 * false = mutex allocation failed. */
bool data_store_init(void);

/* Float access (uses the stored scale factor). set: rounds to the key's
 * scale; get: returns engineering units. */
bool data_store_float_set(data_key_t eKey, float flValue);
bool data_store_float_get(data_key_t eKey, float *pflOut);
