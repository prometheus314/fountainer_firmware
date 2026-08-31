// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Siehe stubs_common.h. */
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "stubs_common.h"
#include "esp_err.h"
#include "debug.h"
#include "logging.h"
#include "event_manager.h"
#include "data_store.h"

stub_state_t g_stub;
int64_t g_mock_time_us = 1000000;   /* 1 s nach "Boot" */

void stub_reset(void)
{
    memset(&g_stub, 0, sizeof g_stub);
    g_stub.reboot_ret = true;
    g_stub.relay_set_ret = true;
    g_stub.relay_get_ret = true;
    g_stub.pressure_read_ret = true;
    g_stub.pressure_mv = 2500; g_stub.pressure_bar = 2.5f;
}

/* ---- debug.h --------------------------------------------------------- */
void logging_output(log_target_t t, debug_level_t l, const char *tag,
                    const char *file, int line, const char *fmt, ...)
{
    (void)t; (void)l; (void)file; (void)line;
    g_stub.log_calls++;
    va_list ap; va_start(ap, fmt);
    char body[220];
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    memcpy(g_stub.log_prev, g_stub.log_last, sizeof g_stub.log_prev);
    snprintf(g_stub.log_last, sizeof g_stub.log_last, "[%s] %s", tag ? tag : "", body);
    if (getenv("STUB_LOG")) printf("    log: %s\n", g_stub.log_last);
}

/* ---- system.h -------------------------------------------------------- */
bool system_reboot_deferred(uint32_t ms)
{
    g_stub.reboot_calls++; g_stub.reboot_delay_ms = ms;
    return g_stub.reboot_ret;
}

/* ---- event_manager.h ------------------------------------------------- */
esp_err_t event_manager_publish(system_event_t ev, const void *data, size_t len)
{
    g_stub.publish_calls++; g_stub.publish_last = ev;
    if ((int)ev >= 0 && (int)ev < EVENT_MAX) g_stub.publish_count[ev]++;
    g_stub.publish_len = len > sizeof g_stub.publish_payload ? sizeof g_stub.publish_payload : len;
    if (data && g_stub.publish_len) memcpy(g_stub.publish_payload, data, g_stub.publish_len);
    return ESP_OK;
}
esp_err_t event_manager_subscribe(system_event_t ev, event_callback_t cb)
{
    if (g_stub.subs_n >= STUB_MAX_SUBS) return ESP_FAIL;
    g_stub.subs[g_stub.subs_n].ev = ev; g_stub.subs[g_stub.subs_n].cb = cb; g_stub.subs_n++;
    return ESP_OK;
}
void stub_deliver(system_event_t ev, const void *data, size_t len)
{
    for (int i = 0; i < g_stub.subs_n; i++)
        if (g_stub.subs[i].ev == ev) g_stub.subs[i].cb(ev, data, len);
}

/* ---- hal.h ----------------------------------------------------------- */
bool hal_relay_set(bool on)
{
    g_stub.relay_set_calls++;
    if (!g_stub.relay_set_ret) return false;
    g_stub.relay_state = on; return true;
}
bool hal_relay_get(bool *out)
{
    if (!g_stub.relay_get_ret) return false;
    *out = g_stub.relay_state; return true;
}
bool hal_pressure_read(uint32_t *mv, float *bar)
{
    g_stub.pressure_read_calls++;
    *mv = g_stub.pressure_mv; *bar = g_stub.pressure_bar;
    return g_stub.pressure_read_ret;
}
void hal_pressure_calibration_set(float range, float scale, int16_t off)
{
    g_stub.calib_calls++; g_stub.calib_range = range; g_stub.calib_scale = scale; g_stub.calib_offset = off;
}
uint32_t hal_pressure_noise_mv_get(void) { return g_stub.noise_mv; }

/* ---- logging.h (strukturiert) ----------------------------------------- */
bool logging_is_enabled_fast(log_level_t l) { (void)l; return true; }
bool logging_emit(log_level_t l, uint8_t mod, uint16_t ev, const int32_t *args, uint8_t argc, const char *txt)
{
    (void)mod; (void)txt;
    g_stub.emit_calls++; g_stub.emit_last_ev = ev; g_stub.emit_last_lvl = (uint8_t)l;
    g_stub.emit_last_argc = argc;
    for (int i = 0; i < 4; i++) g_stub.emit_last_args[i] = (args && i < argc) ? args[i] : 0;
    if (ev == LOG_EVT_PM_RELAY_FAIL) g_stub.emit_count_relay_fail++;
    if (ev == LOG_EVT_PM_SAMPLE)     g_stub.emit_count_sample++;
    if (ev == LOG_EVT_PM_EVENT)      g_stub.emit_count_event++;
    if (ev == LOG_EVT_PM_LABEL)      g_stub.emit_count_label++;
    return true;
}

/* ---- fountain_proto.h ------------------------------------------------- */
bool fountain_proto_alert_send(const char *code, const char *sev, const char *dp,
                               double value, double thr, const char *detail)
{
    (void)dp; (void)thr; (void)detail;
    g_stub.alert_calls++; g_stub.alert_last_value = value;
    snprintf(g_stub.alert_last_code, sizeof g_stub.alert_last_code, "%s", code);
    snprintf(g_stub.alert_last_sev, sizeof g_stub.alert_last_sev, "%s", sev);
    return true;
}

/* ---- pressure_history.h ----------------------------------------------- */
void pressure_history_add(uint16_t mbar, uint16_t status)
{
    g_stub.hist_calls++; g_stub.hist_last_mbar = mbar; g_stub.hist_last_status = status;
}

/* ---- data_store.h ------------------------------------------------------ */
bool data_store_float_set(data_key_t k, float v) { (void)k; g_stub.ds_calls++; g_stub.ds_last = v; return true; }

/* ---- task_measure.h --------------------------------------------------- */
void task_measure_test_block_set(uint32_t s) { g_stub.block_calls++; g_stub.block_s = s; }
