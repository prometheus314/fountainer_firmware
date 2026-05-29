// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "task_manager.h"
#include "pump_manager.h"

/* =============================================================
 * pump_task — the I/O binding of the pure pump_manager, run as
 * callbacks under the task_manager (TM_TASK_PUMP, 200 ms):
 *   read pressure (hal/ADS1115, 5 Hz) -> pm_update -> apply the
 *   relay (hal) -> mirror datapoints -> publish state/fault
 *   events -> log records (1-Hz sample @DEBUG, event summaries,
 *   faults) -> device_alerts -> poll Fon_Fault_Ack/_Event_Label.
 * Config datapoints (Fon_*) are re-applied once per second; the
 * sensor curve feeds hal_pressure_calibration_set (range keeps
 * the original 500-PSI value, changeable per datapoint).
 * Thread-safety: remote requests (command module, WS context)
 * and the cycle share one mutex around the pm instance.
 * ============================================================= */

#define PUMP_TASK_PERIOD_MS 200

/* main_init, before tm_start_all: mutex, event subscriptions, pm_init. */
bool pump_task_init(void);   /* pm instance + config from datapoints */

/* task_manager on_cycle (TM_TASK_PUMP, 200 ms, prio 6, core 1). Always
 * ESP_OK; feeds WD_CH_PUMP via the task_table wrapper. */
esp_err_t pump_task_cycle(tm_task_ctx_t *pstCtx);

/* Remote requests (called from the command module / protocol context).
 * Thread-safe (mutex against the cycle). false = refused by the pump
 * manager (fault latched, min-off pause, starts/hour, above OFF pressure). */
bool pump_request_on(uint32_t ulMaxDurationS);   /* 0 = unlimited */
bool pump_request_off(void);
bool pump_request_restart(void);
bool pump_mode_set(pm_mode_t eMode);

/* Probes. Lock-free reads of the last cycle's snapshot (<= 200 ms stale). */
pm_state_t pump_state_get(void);
bool       pump_idle_get(void);          /* power_mgmt provider */

/* Reboot imminent: force the relay OFF for the rest of this boot (called from
 * main's pre-reboot hook; the cycle keeps running but can no longer switch on). */
void pump_task_shutdown(void);
