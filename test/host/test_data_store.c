// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/core/data_store.c (legacy scaled-integer store): behaviour
 * before init, key range, rounding to the per-key scale in both directions,
 * NULL output, independence of the keys. The mutex is the pthread mock.
 */
#include <math.h>
#include <stdarg.h>
#include "tcheck.h"
#include "data_store.h"
#include "debug.h"

int g_mock_crit_depth;
static int s_slLogCalls;

void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line; (void)fmt;
    s_slLogCalls++;
}

int main(void)
{
    float f = -1.0f;
    TCHECK(!data_store_float_set(DATA_PRESSURE, 1.0f), "before init: set fails");
    TCHECK(!data_store_float_get(DATA_PRESSURE, &f) && f == -1.0f, "before init: get fails, output untouched");

    TCHECK(data_store_init() && s_slLogCalls == 1, "init ok, one log line");
    for (int k = 0; k < DATA_KEY_COUNT; k++) {
        f = -1.0f;
        TCHECK(data_store_float_get((data_key_t)k, &f) && f == 0.0f, "key %d starts at 0", k);
    }

    TCHECK(!data_store_float_set(DATA_KEY_COUNT, 1.0f), "set: key out of range refused");
    TCHECK(!data_store_float_get(DATA_KEY_COUNT, &f), "get: key out of range refused");
    TCHECK(!data_store_float_set((data_key_t)-1, 1.0f), "set: negative key refused");
    TCHECK(!data_store_float_get(DATA_PRESSURE, NULL), "get: NULL output refused");

    /* pressure: milli-bar resolution */
    TCHECK(data_store_float_set(DATA_PRESSURE, 2.3456f) && data_store_float_get(DATA_PRESSURE, &f) &&
           fabsf(f - 2.346f) < 1e-5f, "pressure rounds to 1 mbar (2.3456 -> %.4f)", f);
    data_store_float_set(DATA_PRESSURE, 2.3454f);
    data_store_float_get(DATA_PRESSURE, &f);
    TCHECK(fabsf(f - 2.345f) < 1e-5f, "pressure rounds down below half (2.3454 -> %.4f)", f);

    /* temperature: tenths, negative values round away from zero at .5 */
    data_store_float_set(DATA_ESP_INTERNAL_TEMP, -7.26f);
    data_store_float_get(DATA_ESP_INTERNAL_TEMP, &f);
    TCHECK(fabsf(f + 7.3f) < 1e-5f, "negative temperature rounds to tenths (-7.26 -> %.2f)", f);
    data_store_float_set(DATA_ESP_INTERNAL_TEMP, -0.04f);
    data_store_float_get(DATA_ESP_INTERNAL_TEMP, &f);
    TCHECK(f == 0.0f, "-0.04 rounds to 0 (%.2f)", f);
    data_store_float_set(DATA_ESP_INTERNAL_TEMP, 99.95f);
    data_store_float_get(DATA_ESP_INTERNAL_TEMP, &f);
    TCHECK(fabsf(f - 100.0f) < 1e-4f || fabsf(f - 99.9f) < 1e-4f, "99.95 stays in tenths (%.2f)", f);

    /* keys are independent */
    data_store_float_set(DATA_ESP_INTERNAL_TEMP, 55.5f);
    data_store_float_get(DATA_PRESSURE, &f);
    TCHECK(fabsf(f - 2.345f) < 1e-5f, "writing one key leaves the others alone");
    data_store_float_get(DATA_ESP_INTERNAL_TEMP, &f);
    TCHECK(fabsf(f - 55.5f) < 1e-5f, "chip temperature round trip");

    /* macros */
    TCHECK(DATA_FLOAT_TO_RAW(1.25f, 0.1f) == 13 && DATA_FLOAT_TO_RAW(-1.25f, 0.1f) == -13,
           "DATA_FLOAT_TO_RAW rounds half away from zero");
    TCHECK(fabsf(DATA_RAW_TO_FLOAT(-13, 0.1f) + 1.3f) < 1e-6f, "DATA_RAW_TO_FLOAT");

    /* re-init resets the values */
    TCHECK(data_store_init() && data_store_float_get(DATA_PRESSURE, &f) && f == 0.0f, "re-init zeroes the store");
    TCHECK(s_slLogCalls == 2, "no log line per set/get (only the two init lines)");
    return tcheck_summary("data_store");
}
