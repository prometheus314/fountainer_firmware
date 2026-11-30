// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * pump_scenarios - pressure scenarios for the pump state machine (pump_
 * manager) in plain C, without RTOS/HAL. Mirrors the scenarios of the CLI
 * simulator (simulator/) as a deterministic curve model:
 * normal, fault 1 (too little pressure/delivery), fault 2 (periodic
 * pressure drop -> too many starts), fault 3 (pump dead -> dry run) plus
 * pipe break, leak, sensor failure, hand tapping, overpressure, timed on.
 *
 * The driver ps_run() feeds pm_update() on a 200 ms grid with the firmware
 * defaults (Fon_* from dp_list.def) and returns a result that is checked
 * against the scenario's expectation. Used by the host test
 * (test/host/test_pump_scenarios.c, gcc) and by the on-target self-test
 * (src/selftest/selftest.c, FW_SELFTEST only).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pump_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PS_TICK_MS 200u   /* = PUMP_TASK_PERIOD_MS */

/* Curve model (mbar, s). 0 = feature off. */
typedef struct {
    const char *name;
    const char *title;
    double initial_mbar;       /* pressure at t=0                              */
    double plateau_mbar;       /* target while the pump runs                   */
    double rate_up;            /* mbar/s rise while the pump runs              */
    double leak_rate;          /* mbar/s drop while the pump is off (0 = holds) */
    double leak_floor_mbar;    /* the leak pressure drops down to here         */
    double drop_period_s;      /* periodic drop after every switch-off         */
    double drop_to_mbar, drop_rate;
    double break_after_s;      /* pipe break: from t on, drop to break_to      */
    double break_to_mbar, break_rate;
    double tap_after_s;        /* tapping: pressure is held at tap_mbar for    */
    double tap_mbar, tap_s;    /* tap_s (the pump cannot pump against it)      */
    double tap_off_mbar;       /* level with the tap open and NO pump          */
    double sensor_fail_after_s;/* from t on: sensor_ok=false                   */
    bool   dead;               /* pump delivers nothing: pressure stays put    */
    bool   mode_auto;          /* false = MANUAL + pm_request_on(manual_on_s) */
    uint32_t manual_on_s;      /* duration of the timed on (0 = unlimited)     */
    double duration_s;         /* simulation duration                          */

    /* Expectation */
    pm_fault_t expect_fault;   /* PM_FAULT_NONE = no fault allowed             */
    int    expect_min_cycles;  /* at least this many pump starts               */
    int    expect_max_cycles;  /* at most this many (-1 = don't care)          */
    pm_demand_t expect_demand; /* PM_DEMAND_NONE = not checked                 */
    double expect_fault_before_s; /* fault must occur before t (0 = any)       */
} ps_scenario_t;

typedef struct {
    pm_fault_t fault;          /* first latched fault                          */
    double  fault_at_s;        /* time (-1 = none)                             */
    int     cycles;            /* pump starts (relay off->on edges)            */
    double  max_run_s;         /* longest run                                  */
    double  off_at_bar_min;    /* lowest filtered pressure at an AUTO off      */
    double  p_min_bar, p_max_bar;
    bool    demand_seen[8];    /* pm_demand_t values that occurred              */
    uint32_t ticks;
} ps_result_t;

/* Firmware default configuration (Fon_* defaults from dp_list.def). */
pm_config_t ps_default_config(void);

/* Scenario list. */
const ps_scenario_t *ps_scenarios(size_t *count);

/* Run one scenario. */
void ps_run(const ps_scenario_t *sc, ps_result_t *out);

/* Check the result against the expectation; on a violation writes a short
 * reason into why (why_len bytes). true = met. */
bool ps_check(const ps_scenario_t *sc, const ps_result_t *r, char *why, size_t why_len);

#ifdef __cplusplus
}
#endif
