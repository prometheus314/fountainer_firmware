// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * pump_scenarios - see pump_scenarios.h. Linear curve model (no smoothstep
 * ramps as in the CLI simulator; only thresholds, rates and times matter to
 * the state machine). With FW_SELFTEST also on the target.
 */
#if FW_SELFTEST
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "pump_scenarios.h"

/* ps_default_config — pump manager config with the firmware defaults.
 *
 * Mirrors the Fon_* defaults of dp_list.def (times already converted to ms);
 * keep both in sync when a default changes.
 * Called by: ps_run, ps_check, test/host/test_pump_scenarios.c
 */
pm_config_t ps_default_config(void)
{
    pm_config_t c;
    memset(&c, 0, sizeof(c));
    c.on_bar = 2.0f; c.off_bar = 3.5f; c.critical_bar = 0.3f;
    c.hand_min_bar = 1.7f; c.hand_max_bar = 2.0f;
    c.tank_min_bar = 1.2f; c.tank_max_bar = 1.6f;
    c.filter_alpha = 0.1f;
    c.stable_slope_bar_s = 0.02f;
    c.dry_min_rise_bar = 0.1f;         /* Fon_Dry_Run_Min_Rise 100 mbar */
    c.flow_k_hand = 0.0f; c.flow_k_tank = 0.0f;
    c.drop_confirm_ms = 500;           /* Fon_Pressure_Drop_Rate        */
    c.min_on_ms = 30000; c.min_off_ms = 30000; c.max_on_ms = 300000;
    c.dry_detect_ms = 30000;
    c.recovery_timeout_ms = 10000;     /* Fon_Check_Valve_Timeout       */
    c.hand_max_ms = 20u * 60000u; c.tank_max_ms = 12u * 60000u;
    c.unknown_max_ms = 10u * 60000u;
    c.max_starts_per_hour = 10;
    return c;
}

/* Note on "normal": the plateau must lie ABOVE Fon_Max_Pressure - the EMA
 * never reaches a raw value exactly on the threshold (found on target). */
static const ps_scenario_t s_scenarios[] = {
    { .name = "normal", .title = "Normal cycle (plateau 3.6 bar)",
      .initial_mbar = 40, .plateau_mbar = 3600, .rate_up = 500,
      .mode_auto = true, .duration_s = 120,
      .expect_fault = PM_FAULT_NONE, .expect_min_cycles = 1, .expect_max_cycles = 1 },

    { .name = "fault1-lowflow", .title = "Fault 1: pump never reaches max",
      .initial_mbar = 40, .plateau_mbar = 800, .rate_up = 10,
      .mode_auto = true, .duration_s = 400,
      .expect_fault = PM_FAULT_MAX_RUNTIME, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_fault_before_s = 302 },

    { .name = "fault2-periodic-drop", .title = "Fault 2: periodic pressure drop",
      .initial_mbar = 40, .plateau_mbar = 3600, .rate_up = 500,
      .drop_period_s = 30, .drop_to_mbar = 1500, .drop_rate = 500,
      .mode_auto = true, .duration_s = 1800,
      .expect_fault = PM_FAULT_TOO_MANY_STARTS, .expect_min_cycles = 10, .expect_max_cycles = 10 },

    { .name = "fault3-dead", .title = "Fault 3: pump dead (dry run)",
      .initial_mbar = 40, .plateau_mbar = 40, .rate_up = 0, .dead = true,
      .mode_auto = true, .duration_s = 120,
      .expect_fault = PM_FAULT_DRY_RUN, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_fault_before_s = 32 },

    { .name = "pipebreak", .title = "Pipe break in operation (CRITICAL_LOW)",
      .initial_mbar = 3600, .plateau_mbar = 3600, .rate_up = 500,
      .break_after_s = 20, .break_to_mbar = 100, .break_rate = 2000,
      .mode_auto = true, .duration_s = 120,
      .expect_fault = PM_FAULT_CRITICAL_LOW, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_demand = PM_DEMAND_PIPE_BREAK, .expect_fault_before_s = 40 },

    { .name = "leak", .title = "Leak: slow drop, many starts",
      .initial_mbar = 3600, .plateau_mbar = 3600, .rate_up = 500,
      .leak_rate = 20, .leak_floor_mbar = 40,
      .mode_auto = true, .duration_s = 2400,
      .expect_fault = PM_FAULT_TOO_MANY_STARTS, .expect_min_cycles = 10, .expect_max_cycles = 10 },

    { .name = "sensor-fail", .title = "Sensor failure in operation",
      .initial_mbar = 40, .plateau_mbar = 3600, .rate_up = 500,
      .sensor_fail_after_s = 3,
      .mode_auto = true, .duration_s = 60,
      .expect_fault = PM_FAULT_SENSOR, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_fault_before_s = 3.5 },

    /* Tapping: without the pump the pressure collapses (0.9 bar), with the
     * pump it settles in the hand/tank band -> rise after start >= 100 mbar,
     * classification via the plateau. */
    { .name = "hand", .title = "Hand tapping: plateau 1.85 bar -> HAND",
      .initial_mbar = 3600, .plateau_mbar = 3600, .rate_up = 500,
      .tap_after_s = 5, .tap_mbar = 1850, .tap_off_mbar = 900, .tap_s = 60,
      .mode_auto = true, .duration_s = 200,
      .expect_fault = PM_FAULT_NONE, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_demand = PM_DEMAND_HAND },

    /* FINDING (host test 2026-11-07, decision open): a tank fill where the
     * pressure, with the pump running, falls monotonically from 2.0 bar to
     * the tank plateau of 1.4 bar and stays there latches DRY_RUN after 30 s:
     * there is no rise >= Fon_Dry_Run_Min_Rise, neither from the start value
     * nor from the lowest value. From the pressure alone this picture cannot
     * be told apart from "pump dry, tap closed at 1.4 bar"; suspending the
     * protection in the tank band would mean running dry until
     * Fon_Max_On_Time (5 min). This is a site decision of the operator
     * (e.g. Fon_Dry_Run_Detect_Time > fill time, or guard only while the
     * pressure falls) - deliberately not changed here, the ACTUAL behaviour
     * is documented. */
    { .name = "tank", .title = "Tank fill 1.4 bar (finding: DRY_RUN)",
      .initial_mbar = 3600, .plateau_mbar = 3600, .rate_up = 500,
      .tap_after_s = 5, .tap_mbar = 1400, .tap_off_mbar = 500, .tap_s = 60,
      .mode_auto = true, .duration_s = 200,
      .expect_fault = PM_FAULT_DRY_RUN, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_demand = PM_DEMAND_TANK, .expect_fault_before_s = 50 },

    /* FINDING (host test 2026-11-07, decision open): "shallow" hand tapping -
     * without the pump the pressure only falls to 1.45 bar, with the pump it
     * sits at 1.85 bar (hand band). Latches DRY_RUN after 30 s: the reference
     * is the lowest FILTERED pressure since the start (since 07.11.2026,
     * before that the start value), here 1.754 bar (start value 1.766); the
     * plateau is only 0.096 bar above it, Fon_Dry_Run_Min_Rise demands 0.1.
     * The raw pressure rose by 0.4 bar, but the EMA never reaches the raw
     * minimum. The cause is the position of the hand band (1.7..2.0) right
     * below Fon_Min_Pressure (2.0): any plateau just below ON yields only a
     * minimal rise. The remedy is an operator setting (Fon_Dry_Run_Min_Rise
     * 0.05 bar, or a lower hand band), not a firmware automatism - a smaller
     * minimum rise weakens the dry-run protection.
     * Trace: PS_TRACE=hand-shallow test_pump_scenarios. */
    { .name = "hand-shallow", .title = "Shallow hand tapping (finding: DRY_RUN, rise 0.096 < 0.1)",
      .initial_mbar = 3600, .plateau_mbar = 3600, .rate_up = 500,
      .tap_after_s = 5, .tap_mbar = 1850, .tap_off_mbar = 1450, .tap_s = 60,
      .mode_auto = true, .duration_s = 200,
      .expect_fault = PM_FAULT_DRY_RUN, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_fault_before_s = 50 },

    { .name = "overpressure", .title = "Start above ON: no cycle",
      .initial_mbar = 4800, .plateau_mbar = 4800, .rate_up = 500,
      .mode_auto = true, .duration_s = 300,
      .expect_fault = PM_FAULT_NONE, .expect_min_cycles = 0, .expect_max_cycles = 0 },

    { .name = "manual-timed", .title = "MANUAL timed on 60 s",
      .initial_mbar = 40, .plateau_mbar = 3600, .rate_up = 500,
      .mode_auto = false, .manual_on_s = 60, .duration_s = 120,
      .expect_fault = PM_FAULT_NONE, .expect_min_cycles = 1, .expect_max_cycles = 1 },

    { .name = "manual-unlimited", .title = "MANUAL on without duration -> MAX_RUNTIME",
      .initial_mbar = 40, .plateau_mbar = 3600, .rate_up = 500,
      .mode_auto = false, .manual_on_s = 0, .duration_s = 400,
      .expect_fault = PM_FAULT_MAX_RUNTIME, .expect_min_cycles = 1, .expect_max_cycles = 1,
      .expect_fault_before_s = 302 },
};

/* ps_scenarios — the scenario table and (optionally) its length.
 *
 * Called by: suite_scenarios (selftest.c), test/host/test_pump_scenarios.c
 */
const ps_scenario_t *ps_scenarios(size_t *count)
{
    if (count) *count = sizeof(s_scenarios) / sizeof(s_scenarios[0]);
    return s_scenarios;
}

#ifndef ESP_PLATFORM
#include <stdlib.h>
/* ps_trace_enabled — host only: PS_TRACE=<scenario>|all selects a 1-Hz trace.
 *
 * Called by: ps_run
 */
static bool ps_trace_enabled(const char *name)
{
    const char *want = getenv("PS_TRACE");
    return want && (strcmp(want, "all") == 0 || strcmp(want, name) == 0);
}
#endif

/* toward — move p towards target by at most rate * dt (linear ramp).
 *
 * rate <= 0 means "jump": returns target at once. Never overshoots.
 * Called by: ps_run (pressure model)
 */
static double toward(double p, double target, double rate, double dt)
{
    if (rate <= 0) return target;          /* jump */
    double step = rate * dt;
    if (p < target) return (p + step > target) ? target : p + step;
    if (p > target) return (p - step < target) ? target : p - step;
    return p;
}

/* ps_run — drive the real pump manager through one scenario.
 *
 * Fresh pm instance with ps_default_config, PS_TICK_MS raster starting at
 * 1000 ms. Per tick: advance the pressure model (dead pump, pipe break, tap,
 * periodic drop, pump ramp, leak — first match wins), pm_update, then collect
 * the result (first fault and its time, relay edges = cycles, longest run,
 * lowest AUTO switch-off pressure, demand classes seen, pressure range). The
 * mode/manual request is issued once at t >= 1 s.
 * Called by: suite_scenarios (selftest.c), test/host/test_pump_scenarios.c
 * Calls: pm_init, pm_update, pm_mode_set, pm_request_on, toward
 * Related: ps_check
 */
void ps_run(const ps_scenario_t *sc, ps_result_t *r)
{
    pm_config_t cfg = ps_default_config();
    pm_t pm;
    memset(r, 0, sizeof(*r));
    r->fault_at_s = -1;
    r->off_at_bar_min = 99;
    r->p_min_bar = 99; r->p_max_bar = -1;

    pm_init(&pm, &cfg);
    const double dt = PS_TICK_MS / 1000.0;
    double p = sc->initial_mbar;
    double t = 0;
    uint64_t now = 1000;
    bool prev_relay = false;
    double run_start = 0;
    double last_off_t = -1e9;
    double drop_until = -1;
    bool manual_sent = false;

    uint32_t n_ticks = (uint32_t)(sc->duration_s * 1000.0 / PS_TICK_MS) + 1;
    for (uint32_t k = 0; k < n_ticks; k++, now += PS_TICK_MS) {
        t = k * dt;
        bool relay = pm_relay_get(&pm);

        /* Pressure model */
        if (sc->dead) {
            /* nothing */
        } else if (sc->break_after_s > 0 && t >= sc->break_after_s) {
            p = toward(p, sc->break_to_mbar, sc->break_rate, dt);
        } else if (sc->tap_after_s > 0 && t >= sc->tap_after_s && t < sc->tap_after_s + sc->tap_s) {
            /* Tapping: without the pump the pressure sags below the tapping
             * plateau (the tap draws more than flows in), with the pump it
             * settles at tap_mbar -> the rise after the start is the real
             * dry-run evidence (Fon_Dry_Run_Min_Rise). */
            p = toward(p, relay ? sc->tap_mbar : sc->tap_off_mbar, relay ? sc->rate_up : 300, dt);
        } else if (t < drop_until) {
            p = toward(p, sc->drop_to_mbar, sc->drop_rate, dt);
        } else if (relay) {
            p = toward(p, sc->plateau_mbar, sc->rate_up, dt);
        } else if (sc->leak_rate > 0) {
            p = toward(p, sc->leak_floor_mbar, sc->leak_rate, dt);
        }
        /* periodic drop: drop_period_s after the last switch-off */
        if (sc->drop_period_s > 0 && !relay && last_off_t > -1e8 &&
            t - last_off_t >= sc->drop_period_s && t >= drop_until) {
            drop_until = t + (sc->drop_to_mbar < p ? (p - sc->drop_to_mbar) / sc->drop_rate : 0) + 2.0;
            last_off_t = t;   /* next drop only after another off/period */
        }

        bool sensor_ok = !(sc->sensor_fail_after_s > 0 && t >= sc->sensor_fail_after_s);
        float bar = (float)(p / 1000.0);
        pm_update(&pm, bar, sensor_ok, now);
        r->ticks++;
#ifndef ESP_PLATFORM
        /* Host diagnostics: PS_TRACE=<name> (or "all") writes raw pressure,
         * filter, dry-run reference and state to stderr once per second. */
        if (ps_trace_enabled(sc->name) && (k % (1000 / PS_TICK_MS)) == 0)
            fprintf(stderr, "%-12s t=%5.0f p=%.3f f=%.3f ref=%.3f relay=%d st=%d fault=%d dem=%d\n",
                    sc->name, t, bar, pm.m.pressure_filtered_bar, pm.start_bar,
                    pm_relay_get(&pm), (int)pm.state, (int)pm.fault, (int)pm.m.demand);
#endif

        if (!manual_sent && t >= 1.0) {
            manual_sent = true;
            if (sc->mode_auto) pm_mode_set(&pm, PM_MODE_AUTO, now);
            else pm_request_on(&pm, sc->manual_on_s, now);
        }

        relay = pm_relay_get(&pm);
        if (relay && !prev_relay) { r->cycles++; run_start = t; }
        if (!relay && prev_relay) {
            double run = t - run_start;
            if (run > r->max_run_s) r->max_run_s = run;
            last_off_t = t;
            if (pm.fault == PM_FAULT_NONE && pm.mode == PM_MODE_AUTO &&
                pm.m.pressure_filtered_bar < r->off_at_bar_min)
                r->off_at_bar_min = pm.m.pressure_filtered_bar;
        }
        if ((int)pm.m.demand >= 0 && (int)pm.m.demand < 8) r->demand_seen[pm.m.demand] = true;
        if (pm.fault != PM_FAULT_NONE && r->fault == PM_FAULT_NONE) {
            r->fault = pm.fault; r->fault_at_s = t;
        }
        if (bar < r->p_min_bar) r->p_min_bar = bar;
        if (bar > r->p_max_bar) r->p_max_bar = bar;
        prev_relay = relay;
    }
    if (prev_relay && t - run_start > r->max_run_s) r->max_run_s = t - run_start;
}

/* ps_check — compare a scenario result with the scenario's expectation.
 *
 * Checks, in this order: expected fault, fault deadline, number of pump
 * starts, expected demand class, and two invariants that hold for every
 * scenario (no regular AUTO switch-off below the OFF threshold, no run longer
 * than max_on). On the first violation writes a short reason into why
 * (n bytes) and returns false; true with an empty reason otherwise.
 * Called by: suite_scenarios (selftest.c), test/host/test_pump_scenarios.c
 */
bool ps_check(const ps_scenario_t *sc, const ps_result_t *r, char *why, size_t n)
{
    const pm_config_t cfg = ps_default_config();
    if (r->fault != sc->expect_fault) {
        snprintf(why, n, "fault %d, expected %d (t=%.1f)", (int)r->fault, (int)sc->expect_fault, r->fault_at_s);
        return false;
    }
    if (sc->expect_fault != PM_FAULT_NONE && sc->expect_fault_before_s > 0 &&
        r->fault_at_s > sc->expect_fault_before_s) {
        snprintf(why, n, "fault only at t=%.1f, expected before %.1f", r->fault_at_s, sc->expect_fault_before_s);
        return false;
    }
    if (r->cycles < sc->expect_min_cycles ||
        (sc->expect_max_cycles >= 0 && r->cycles > sc->expect_max_cycles)) {
        snprintf(why, n, "%d starts, expected %d..%d", r->cycles, sc->expect_min_cycles, sc->expect_max_cycles);
        return false;
    }
    if (sc->expect_demand != PM_DEMAND_NONE && !r->demand_seen[sc->expect_demand]) {
        snprintf(why, n, "demand %d never seen", (int)sc->expect_demand);
        return false;
    }
    /* Every regular AUTO switch-off point lies at/above off_bar. */
    if (r->off_at_bar_min < 99 && r->off_at_bar_min < cfg.off_bar - 0.001) {
        snprintf(why, n, "AUTO off at %.2f bar < off %.2f", r->off_at_bar_min, cfg.off_bar);
        return false;
    }
    /* No run longer than max_on + 1 tick (max-runtime protection). */
    if (r->max_run_s > cfg.max_on_ms / 1000.0 + 0.5) {
        snprintf(why, n, "longest run %.1f s > max_on", r->max_run_s);
        return false;
    }
    why[0] = 0;
    return true;
}

#endif /* FW_SELFTEST */
