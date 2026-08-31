// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Gemeinsame Host-Stubs fuer die Modultests von command.c, network_config.c
 * und pump_task.c: Logging-Senke, Reboot, Event-Manager, HAL, Zeit. Alle
 * Stubs zeichnen ihre Aufrufe in g_stub auf, der Test prueft sie.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "system_events.h"

#define STUB_MAX_SUBS 16

typedef struct {
    /* logging_output */
    int  log_calls;
    char log_last[256];
    char log_prev[256];
    /* system_reboot_deferred */
    int  reboot_calls; uint32_t reboot_delay_ms; bool reboot_ret;
    /* event_manager */
    int  publish_calls; system_event_t publish_last; uint8_t publish_payload[64]; size_t publish_len;
    int  publish_count[EVENT_MAX];
    struct { system_event_t ev; void (*cb)(system_event_t, const void *, size_t); } subs[STUB_MAX_SUBS];
    int  subs_n;
    /* hal */
    bool relay_set_ret; bool relay_state; int relay_set_calls;
    bool relay_get_ret;
    bool pressure_read_ret; uint32_t pressure_mv; float pressure_bar; int pressure_read_calls;
    float calib_range; float calib_scale; int16_t calib_offset; int calib_calls;
    uint32_t noise_mv;
    /* logging_emit */
    int  emit_calls; uint16_t emit_last_ev; int32_t emit_last_args[4]; uint8_t emit_last_argc; uint8_t emit_last_lvl;
    int  emit_count_relay_fail; int emit_count_sample; int emit_count_event; int emit_count_label;
    /* fountain_proto_alert_send */
    int  alert_calls; char alert_last_code[32]; char alert_last_sev[16]; double alert_last_value;
    /* pressure_history_add */
    int  hist_calls; uint16_t hist_last_mbar; uint16_t hist_last_status;
    /* data_store_float_set */
    int  ds_calls; float ds_last;
    /* task_measure_test_block_set */
    int  block_calls; uint32_t block_s;
} stub_state_t;

extern stub_state_t g_stub;
extern int64_t g_mock_time_us;

void stub_reset(void);
/* an alle Subscriber eines Events ausliefern (Event-Manager-Ersatz) */
void stub_deliver(system_event_t ev, const void *data, size_t len);
