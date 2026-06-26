// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "task_table.h"
#include "task_measure.h"
#include "pump_task.h"
#include "canopen_task.h"
#include "watchdog_table.h"

/* Monitor callback lives in main.c (same module). */
extern esp_err_t main_monitor_cycle(tm_task_ctx_t *pstCtx);

/* Cycle wrappers: report the app-watchdog heartbeat ONLY after a completed,
 * successful cycle (channel IDs are main knowledge — the device layer must
 * not include watchdog_table). One wrapper per task, same shape:
 *   measure_cycle_supervised — TM_TASK_MEASURE (5 s, prio 4, core 1): sensing,
 *                              WD_CH_MEASURE.
 *   monitor_cycle_supervised — TM_TASK_MONITOR (5 s, prio 3, core 0): system
 *                              metrics (main_monitor_cycle), WD_CH_MONITOR.
 *   pump_cycle_supervised    — TM_TASK_PUMP (200 ms, prio 6, core 1): the
 *                              safety-critical control loop; the 2-s
 *                              WD_CH_PUMP deadline escalates to a reboot
 *                              after one grace period.
 *   canopen_cycle_supervised — TM_TASK_CANOPEN (10 ms, prio 5, core 0; blocks
 *                              in twai_receive up to the period): WD_CH_CANOPEN
 *                              only restarts the TWAI driver, never reboots.
 * Called by: task_manager periodic loop
 * Calls: the module cycle function, wd_heartbeat
 */
#define SUPERVISED_CYCLE(name, fn, ch)                                        \
    static esp_err_t name(tm_task_ctx_t *pstCtx)                              \
    {                                                                         \
        esp_err_t err = fn(pstCtx);                                           \
        if (err == ESP_OK) wd_heartbeat(ch);                                  \
        return err;                                                           \
    }
SUPERVISED_CYCLE(measure_cycle_supervised, measure_task_cycle, WD_CH_MEASURE)
SUPERVISED_CYCLE(monitor_cycle_supervised, main_monitor_cycle, WD_CH_MONITOR)
SUPERVISED_CYCLE(pump_cycle_supervised,    pump_task_cycle,    WD_CH_PUMP)
SUPERVISED_CYCLE(canopen_cycle_supervised, canopen_task_cycle, WD_CH_CANOPEN)

/* twdt_subscribe is safe now: work package 4 raises the TWDT timeout to
 * 60 s (PANIC), well above the 5-s periods + cycle budgets. */
/* s_astDefs — the project's periodic task table, indexed by tm_task_id_t
 * (task_table.h). period/max_runtime feed EVT_TASK_CYCLE_OVERRUN, stack_size
 * the EVT_TASK_STACK_LOW check and System_Min_Stack_Free. */
static const tm_periodic_task_def_t s_astDefs[TM_TASK_COUNT] = {
    [TM_TASK_MEASURE] = {
        .name           = "task_measure",
        .on_start       = measure_task_start,
        .on_cycle       = measure_cycle_supervised,
        .on_stop        = measure_task_stop,
        .user_arg       = NULL,
        .period_ms      = MEASURE_PRESSURE_PERIOD_MS,   /* 5000 ms */
        .max_runtime_ms = 2000,      /* DHT22 + I2C + statemachine budget */
        .stack_size     = 4096,
        .priority       = 4,
        .core_id        = 1,
        .twdt_subscribe = true,
    },
    [TM_TASK_MONITOR] = {
        .name           = "main_monitor",
        .on_start       = NULL,
        .on_cycle       = monitor_cycle_supervised,
        .on_stop        = NULL,
        .user_arg       = NULL,
        .period_ms      = 5000,
        .max_runtime_ms = 1000,
        .stack_size     = 4096,
        .priority       = 3,
        .core_id        = 0,
        .twdt_subscribe = true,
    },
    [TM_TASK_PUMP] = {
        .name           = "pump_task",
        .on_start       = NULL,          /* pump_task_init runs in main_init */
        .on_cycle       = pump_cycle_supervised,
        .on_stop        = NULL,
        .user_arg       = NULL,
        .period_ms      = PUMP_TASK_PERIOD_MS,   /* 200 ms (5 Hz pressure) */
        .max_runtime_ms = 100,           /* ADS1115 single shot ~10 ms      */
        .stack_size     = 4096,
        .priority       = 6,             /* control beats telemetry         */
        .core_id        = 1,
        .twdt_subscribe = true,
    },
    [TM_TASK_CANOPEN] = {
        .name           = "canopen",
        .on_start       = NULL,          /* canopen_init runs in main_init  */
        .on_cycle       = canopen_cycle_supervised,
        .on_stop        = NULL,
        .user_arg       = NULL,
        .period_ms      = CANOPEN_TASK_PERIOD_MS,   /* 10 ms: SDO latency  */
        .max_runtime_ms = 500,           /* an SDO write may hit NVS        */
        .stack_size     = 6144,          /* cJSON dp_write path + TWAI      */
        .priority       = 5,
        .core_id        = 0,             /* core 1 stays with the control loop */
        .twdt_subscribe = true,
    },
};

/* task_table_register_all — register every entry of s_astDefs with task_manager.
 *
 * Stops at the first error. Tasks are created/started later by tm_start_all.
 * Called by: main_init (after tm_init, before task_com_start / tm_start_all)
 * Calls: tm_register_periodic
 */
esp_err_t task_table_register_all(void)
{
    for (tm_task_id_t id = 0; id < TM_TASK_COUNT; id++) {
        esp_err_t err = tm_register_periodic(id, &s_astDefs[id]);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
