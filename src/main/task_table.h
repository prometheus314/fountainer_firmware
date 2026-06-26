// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include "esp_err.h"
#include "task_manager.h"

/* =============================================================
 * task_table — the PROJECT's cyclic tasks under task_manager
 * control (the component itself is project-agnostic).
 *
 * Managed here: task_measure (device sensing + pump tick) and
 * main_monitor (system metrics, power tick, supervision).
 * NOT managed: fp_task/fp_tx (protocol component), the WS client
 * task, com_starter, one-shot tasks (OTA, reboot).
 * ============================================================= */

/* Task ids = indices into task_table.c s_astDefs; also used by main's
 * System_Min_Stack_Free scan (tm_get_stack_watermark over all ids).
 *   TM_TASK_MEASURE  task_measure: 5-s sensing (pressure mV, chip temp, DHT22
 *                    every 60 s), prio 4, core 1 -> WD_CH_MEASURE
 *   TM_TASK_MONITOR  main_monitor_cycle: 5-s system metrics, power/link/trial
 *                    ticks, EVT_MONITOR_TICK, prio 3, core 0 -> WD_CH_MONITOR */
enum {
    TM_TASK_MEASURE = 0,
    TM_TASK_MONITOR,
    TM_TASK_PUMP,          /* pump_task: 200-ms pressure/state-machine cycle */
    TM_TASK_CANOPEN,       /* canopen_task: 10-ms CAN rx/tick (CANopen slave) */

    TM_TASK_COUNT
};

/* Registers all configured tasks; call once after tm_init(). */
esp_err_t task_table_register_all(void);
