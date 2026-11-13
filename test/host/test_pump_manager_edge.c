// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Edge cases of the pure pump state machine (src/device/pump_manager.c) that
 * test_pump_manager.c and the pressure scenarios do not reach: the timed-on
 * ceiling, events left open by an Off request, the start-history ring over
 * more than one hour, the min-off gate, request refusals, the fresh-timestamp
 * guard, filter/slope/plateau arithmetic, the flow model and the score.
 * Pure: no mocks, time and pressure are parameters.
 */
#include <math.h>
#include <string.h>
#include "tcheck.h"
#include "pump_manager.h"

/* Compact timings (as test_pump_manager.c), alpha 1 = no smoothing. */
static pm_config_t cfg_fast(void)
{
    pm_config_t c = {
        .on_bar = 2.0f, .off_bar = 3.5f, .critical_bar = 0.3f,
        .hand_min_bar = 1.7f, .hand_max_bar = 2.0f,
        .tank_min_bar = 1.2f, .tank_max_bar = 1.6f,
        .filter_alpha = 1.0f,
        .stable_slope_bar_s = 0.05f,
        .dry_min_rise_bar = 0.1f,
        .flow_k_hand = 0.0f, .flow_k_tank = 0.0f,
        .drop_confirm_ms = 3000,
        .min_on_ms = 5000, .min_off_ms = 4000, .max_on_ms = 60000,
        .dry_detect_ms = 10000,
        .recovery_timeout_ms = 10000,
        .hand_max_ms = 60000, .tank_max_ms = 60000, .unknown_max_ms = 20000,
        .max_starts_per_hour = 5,
    };
    return c;
}

/* n ticks of 200 ms at a constant pressure. */
static void run(pm_t *pm, uint64_t *now, float bar, int n)
{
    for (int i = 0; i < n; i++) {
        *now += 200;
        pm_update(pm, bar, true, *now);
    }
}

/* Ticks with a pressure that rises by step per tick up to top (a pumping pump). */
static void run_rising(pm_t *pm, uint64_t *now, float *p, float step, float top, int n)
{
    for (int i = 0; i < n && pm->relay_on; i++) {
        *now += 200;
        if (*p < top) *p += step;
        pm_update(pm, *p, true, *now);
    }
}

/* A timed-on of exactly the manual ceiling (or one clamped to it) must end in
 * the clean timed-off, not in a MAX_RUNTIME fault. */
static void test_timed_on_at_ceiling(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000; float p = 1.0f;
    pm_init(&pm, &c);
    pm_update(&pm, p, true, now);

    TCHECK(pm_request_on(&pm, PM_MANUAL_MAX_ON_S, now), "timed-on %u s accepted", PM_MANUAL_MAX_ON_S);
    uint64_t start = now;
    run_rising(&pm, &now, &p, 0.01f, 3.0f, 6000);
    TCHECK(!pm.relay_on && now - start == (uint64_t)PM_MANUAL_MAX_ON_S * 1000u,
           "ceiling: pump off exactly at %u s (ran %llu ms)", PM_MANUAL_MAX_ON_S,
           (unsigned long long)(now - start));
    TCHECK(pm.fault == PM_FAULT_NONE && pm.state == PM_STATE_RECOVERING,
           "ceiling: clean timed-off, no MAX_RUNTIME fault (fault=%d state=%d)", (int)pm.fault, (int)pm.state);

    /* Same for a request above the ceiling (clamped). */
    pm_init(&pm, &c); now = 1000; p = 1.0f;
    pm_update(&pm, p, true, now);
    TCHECK(pm_request_on(&pm, 5000, now), "timed-on 5000 s accepted (clamped)");
    start = now;
    run_rising(&pm, &now, &p, 0.01f, 3.0f, 6000);
    TCHECK(!pm.relay_on && pm.fault == PM_FAULT_NONE &&
           now - start == (uint64_t)PM_MANUAL_MAX_ON_S * 1000u,
           "clamped: clean timed-off at the ceiling (fault=%d, %llu ms)", (int)pm.fault,
           (unsigned long long)(now - start));

    /* The protection itself stays: a timed-on that cannot stop because min-on
     * has not elapsed still faults at the ceiling. */
    c.min_on_ms = 2000000;                      /* absurd: longer than the ceiling */
    pm_init(&pm, &c); now = 1000; p = 1.0f;
    pm_update(&pm, p, true, now);
    pm_request_on(&pm, PM_MANUAL_MAX_ON_S, now);
    start = now;
    run_rising(&pm, &now, &p, 0.01f, 3.0f, 6000);
    TCHECK(!pm.relay_on && pm.fault == PM_FAULT_MAX_RUNTIME &&
           now - start == (uint64_t)PM_MANUAL_MAX_ON_S * 1000u,
           "ceiling with min-on not elapsed: MAX_RUNTIME still latches (fault=%d)", (int)pm.fault);
}

/* An unlimited manual run and an AUTO run keep max_on_ms as their limit. */
static void test_max_runtime_limits_kept(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000; float p = 1.0f;
    pm_init(&pm, &c);
    pm_update(&pm, p, true, now);
    pm_request_on(&pm, 0, now);
    uint64_t start = now;
    run_rising(&pm, &now, &p, 0.01f, 3.0f, 1000);
    TCHECK(pm.fault == PM_FAULT_MAX_RUNTIME && now - start == c.max_on_ms,
           "unlimited manual on: MAX_RUNTIME at max_on_ms (%llu ms)", (unsigned long long)(now - start));

    /* Off request shortly before max_on: deadline = now, stops cleanly. */
    pm_init(&pm, &c); now = 1000; p = 1.0f;
    pm_update(&pm, p, true, now);
    pm_request_on(&pm, 0, now);
    for (int i = 0; i < 299; i++) { now += 200; if (p < 3.0f) p += 0.01f; pm_update(&pm, p, true, now); }
    TCHECK(pm.relay_on && pm.fault == PM_FAULT_NONE, "precondition: still running at 59.8 s");
    pm_request_off(&pm, now);
    run(&pm, &now, p, 1);
    TCHECK(!pm.relay_on && pm.fault == PM_FAULT_NONE && pm.state == PM_STATE_RECOVERING,
           "off at 59.8 s of 60 s: clean stop on the next tick, no fault");
}

/* An Off request while a demand event is open (pump not running) must close
 * the event; MANUAL/IDLE has no other path that would. */
static void test_off_closes_open_event(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;

    /* (a) during PRESSURE_DROP */
    pm_init(&pm, &c);
    pm_update(&pm, 3.0f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    run(&pm, &now, 1.5f, 2);
    TCHECK(pm.state == PM_STATE_PRESSURE_DROP && pm.event_start_ms != 0, "precondition: PRESSURE_DROP, event open");
    TCHECK(pm_request_off(&pm, now) && pm.state == PM_STATE_IDLE && pm.mode == PM_MODE_MANUAL,
           "off in PRESSURE_DROP: IDLE/MANUAL");
    run(&pm, &now, 1.5f, 500);                  /* 100 s in MANUAL/IDLE */
    TCHECK(pm.event_start_ms == 0 && pm.m.event_duration_ms == 0,
           "off in PRESSURE_DROP: event closed (duration %u ms)", (unsigned)pm.m.event_duration_ms);
    TCHECK(pm.m.demand == PM_DEMAND_NONE && pm.m.anomaly_score == 5,
           "off in PRESSURE_DROP: no duration score building up (score %u)", pm.m.anomaly_score);

    /* (b) during RECOVERING after a restart request */
    pm_init(&pm, &c); now = 1000;
    pm_update(&pm, 1.0f, true, now);
    pm_request_on(&pm, 0, now);
    float p = 1.0f;
    for (int i = 0; i < 50; i++) { now += 200; p += 0.01f; pm_update(&pm, p, true, now); }
    TCHECK(pm_request_restart(&pm, now) && pm.state == PM_STATE_RECOVERING && pm.event_start_ms != 0,
           "precondition: RECOVERING with the event still open");
    pm_request_off(&pm, now);
    run(&pm, &now, p, 500);
    TCHECK(pm.state == PM_STATE_IDLE && pm.event_start_ms == 0 && pm.m.event_duration_ms == 0,
           "off in RECOVERING: event closed (duration %u ms)", (unsigned)pm.m.event_duration_ms);

    /* (c) a later manual on opens a FRESH event (start pressure of now). */
    TCHECK(pm_request_on(&pm, 0, now) && pm.event_start_ms == now &&
           fabsf(pm.m.event_start_bar - p) < 1e-6f, "next on: fresh event at the current pressure");
}

/* Start history: the hourly guard counts only starts of the last 3600 s and
 * the 16-entry ring survives a wrap. */
static void test_start_history_ring(void)
{
    pm_config_t c = cfg_fast();
    c.max_starts_per_hour = 3;
    c.min_on_ms = 1000; c.min_off_ms = 1000;
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 1.0f, true, now);

    int ok = 0;
    for (int i = 0; i < 3; i++) {
        if (pm_request_on(&pm, 0, now)) ok++;
        run(&pm, &now, 1.5f, 6);                /* 1.2 s on (rise 0.5 bar: no dry run) */
        pm_request_off(&pm, now);
        run(&pm, &now, 1.5f, 80);               /* stop, recover, lockout -> IDLE */
        pm.m.pressure_filtered_bar = 1.0f;
    }
    TCHECK(ok == 3 && pm.m.cycles_total == 3 && pm.m.starts_last_hour == 3, "3 starts counted (%u)", pm.m.starts_last_hour);
    TCHECK(!pm_request_on(&pm, 0, now) && !pm.relay_on, "4th start within the hour refused");

    now += 3600000;                             /* one hour later */
    pm_update(&pm, 1.0f, true, now);
    TCHECK(pm.m.starts_last_hour == 0, "after one hour the history has expired (%u)", pm.m.starts_last_hour);
    TCHECK(pm_request_on(&pm, 0, now), "start accepted again after the hour");
    run(&pm, &now, 1.5f, 6);
    pm_request_off(&pm, now);
    run(&pm, &now, 1.5f, 80);

    /* 20 more starts, one per hour: the ring index wraps, the count stays 1. */
    c.max_starts_per_hour = 16;
    pm_config_set(&pm, &c);
    bool bAll = true;
    for (int i = 0; i < 20; i++) {
        now += 3700000;
        pm_update(&pm, 1.0f, true, now);
        bAll = bAll && pm_request_on(&pm, 0, now);
        run(&pm, &now, 1.5f, 6);
        bAll = bAll && pm.m.starts_last_hour == 1;
        pm_request_off(&pm, now);
        run(&pm, &now, 1.5f, 80);
    }
    TCHECK(bAll && pm.starts_idx < PM_START_HISTORY && pm.m.cycles_total == 24,
           "ring wrap: 20 hourly starts, each alone in its hour (idx %u, total %u)",
           pm.starts_idx, (unsigned)pm.m.cycles_total);
}

/* AUTO: too many short cycles latch TOO_MANY_STARTS before the next start. */
static void test_auto_start_guard(void)
{
    pm_config_t c = cfg_fast();
    c.max_starts_per_hour = 2;
    c.min_on_ms = 1000; c.min_off_ms = 1000; c.drop_confirm_ms = 400; c.recovery_timeout_ms = 1000;
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 3.6f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    int starts = 0; bool prev = false;
    for (int i = 0; i < 400 && pm.fault == PM_FAULT_NONE; i++) {
        now += 200;
        pm_update(&pm, pm.relay_on ? 3.6f : 1.5f, true, now);   /* leaky plant */
        if (pm.relay_on && !prev) starts++;
        prev = pm.relay_on;
    }
    TCHECK(starts == 2 && pm.fault == PM_FAULT_TOO_MANY_STARTS && !pm.relay_on,
           "AUTO: third start within the hour -> TOO_MANY_STARTS (starts=%d fault=%d)", starts, (int)pm.fault);
    TCHECK(pm_dp_state_get(&pm) == 5 && pm_idle_get(&pm), "fault: dp_state 5, idle for power management");
    TCHECK(!pm_request_on(&pm, 0, now) && !pm_request_restart(&pm, now), "fault: on and restart refused");
    TCHECK(!pm_fault_ack(&pm, false, now) && pm.state == PM_STATE_FAULT, "ack with a bad sensor refused");
    TCHECK(pm_fault_ack(&pm, true, now) && pm.state == PM_STATE_IDLE && pm.fault == PM_FAULT_NONE, "ack -> IDLE");
    TCHECK(!pm_fault_ack(&pm, true, now), "second ack without a fault refused");
}

/* AUTO start inside the min-off pause waits in LOCKOUT, then starts. */
static void test_min_off_gate_auto(void)
{
    pm_config_t c = cfg_fast();
    c.min_off_ms = 20000; c.recovery_timeout_ms = 1000; c.drop_confirm_ms = 400;
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 1.0f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    uint64_t t_stop = 0, t_restart = 0; bool prev = false; int starts = 0;
    for (int i = 0; i < 400; i++) {
        now += 200;
        pm_update(&pm, pm.relay_on ? 3.6f : 1.5f, true, now);
        if (!pm.relay_on && prev && !t_stop) t_stop = now;
        if (pm.relay_on && !prev) { starts++; if (starts == 2) { t_restart = now; break; } }
        prev = pm.relay_on;
    }
    TCHECK(starts == 2 && t_stop && t_restart - t_stop >= c.min_off_ms,
           "AUTO restart only after min-off (%llu ms pause, min %u)",
           (unsigned long long)(t_restart - t_stop), (unsigned)c.min_off_ms);
    TCHECK(t_restart - t_stop <= c.min_off_ms + c.drop_confirm_ms + 800,
           "AUTO restart promptly after min-off (%llu ms)", (unsigned long long)(t_restart - t_stop));
}

/* Manual requests: refusals and the mode side effects. */
static void test_request_rules(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    TCHECK(!pm_request_on(&pm, 0, now) && pm.state == PM_STATE_INIT, "INIT: on refused");
    TCHECK(pm_dp_state_get(&pm) == 0 && !pm_idle_get(&pm), "INIT: dp_state 0, not idle");
    pm_update(&pm, 3.5f, true, now);
    TCHECK(!pm_request_on(&pm, 0, now), "at the OFF threshold: on refused");
    run(&pm, &now, 3.49f, 1);
    TCHECK(pm_request_on(&pm, 0, now) && pm.mode == PM_MODE_MANUAL && pm.state == PM_STATE_RUNNING,
           "just below OFF: on accepted, MANUAL/RUNNING");
    TCHECK(pm_dp_state_get(&pm) == 2 && !pm_idle_get(&pm), "running: dp_state 2, busy");
    TCHECK(pm_request_on(&pm, 60, now) && pm.m.cycles_total == 1,
           "second on while running: accepted, no second start counted");
    run(&pm, &now, 3.49f, 1);
    TCHECK(pm.m.remaining_s == 59 || pm.m.remaining_s == 60, "timed-on: remaining follows the duration (%u s)",
           (unsigned)pm.m.remaining_s);
    TCHECK(pm_mode_set(&pm, PM_MODE_MANUAL, now) && pm.manual_until_ms == 0, "Manual while running clears the deadline");
    TCHECK(pm_mode_set(&pm, PM_MODE_AUTO, now) && pm.mode == PM_MODE_AUTO && pm.relay_on, "Auto while running keeps the pump on");
    run(&pm, &now, 3.6f, 30);
    TCHECK(!pm.relay_on && pm.state != PM_STATE_FAULT, "AUTO takes over: stops above OFF after min-on");
    TCHECK(pm_dp_state_get(&pm) == 3, "AUTO, pump off: dp_state 3");

    /* restart: immediate off even inside min-on, min-off still honoured */
    pm_init(&pm, &c); now = 1000;
    pm_update(&pm, 1.0f, true, now);
    pm_request_on(&pm, 0, now);
    run(&pm, &now, 1.2f, 2);
    TCHECK(pm_request_restart(&pm, now) && !pm.relay_on && pm.state == PM_STATE_RECOVERING,
           "restart: off at once (min-on not enforced)");
    TCHECK(!pm_request_on(&pm, 0, now), "on inside the min-off pause refused");
    run(&pm, &now, 1.2f, 20);
    TCHECK(pm_request_on(&pm, 0, now), "on after the min-off pause accepted");
    TCHECK(pm_request_restart(&pm, now) && pm_request_restart(&pm, now), "restart with the pump off is a no-op (true)");
}

/* Off while running: deferred to min-on, never a negative/huge remaining. */
static void test_off_deferral(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 1.0f, true, now);
    pm_request_on(&pm, 0, now);
    uint64_t start = now;
    run(&pm, &now, 1.3f, 5);                    /* 1 s */
    pm_request_off(&pm, now);
    TCHECK(pm.relay_on && pm.manual_until_ms == start + c.min_on_ms, "off inside min-on: deadline = start + min-on");
    run(&pm, &now, 1.3f, 1);
    TCHECK(pm.m.remaining_s <= 4, "remaining shows the min-on rest (%u s)", (unsigned)pm.m.remaining_s);
    run(&pm, &now, 1.3f, 19);
    TCHECK(!pm.relay_on && now - start == c.min_on_ms, "pump off exactly at min-on (%llu ms)", (unsigned long long)(now - start));
}

/* A request stamped NEWER than the cycle's own timestamp must not underflow. */
static void test_fresh_timestamp_guard(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 10000;
    pm_init(&pm, &c);
    pm_update(&pm, 1.0f, true, now);
    TCHECK(pm_request_on(&pm, 0, now + 150), "on stamped 150 ms after the cycle time");
    pm_update(&pm, 1.0f, true, now + 100);      /* cycle with an OLDER timestamp */
    TCHECK(pm.relay_on && pm.fault == PM_FAULT_NONE && pm.m.run_time_s == 0,
           "older cycle time: no MAX_RUNTIME/dry-run from an underflow (fault=%d)", (int)pm.fault);
}

/* Sensor fault: immediate latch in every state, demand SENSOR_FAULT, min-off
 * applies after the ack when the pump was running. */
static void test_sensor_fault(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 1.0f, false, now);
    TCHECK(pm.state == PM_STATE_FAULT && pm.fault == PM_FAULT_SENSOR && !pm.relay_on, "INIT + bad sensor -> FAULT");
    TCHECK(pm_fault_ack(&pm, true, now), "ack");
    TCHECK(pm_request_on(&pm, 0, now), "never ran: on allowed right after the ack");
    run(&pm, &now, 1.5f, 3);
    now += 200; pm_update(&pm, 1.5f, false, now);
    TCHECK(!pm.relay_on && pm.fault == PM_FAULT_SENSOR && pm.m.demand == PM_DEMAND_SENSOR_FAULT &&
           pm.pump_stop_ms == now, "running + bad sensor -> relay off, stop stamped");
    pm_fault_ack(&pm, true, now);
    TCHECK(!pm_request_on(&pm, 0, now + 1000), "after the ack the min-off pause still applies");
    TCHECK(pm_request_on(&pm, 0, now + c.min_off_ms), "on accepted once min-off elapsed");
}

/* Critical low: only a system that WAS pressurized faults; an empty one may fill. */
static void test_critical_low(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 0.1f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    run(&pm, &now, 0.1f, 20);
    TCHECK(pm.relay_on && pm.fault == PM_FAULT_NONE, "empty system (0.1 bar): AUTO starts pumping, no fault");

    pm_init(&pm, &c); now = 1000;
    pm_update(&pm, 3.0f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    run(&pm, &now, 1.9f, 1);                    /* event starts pressurized */
    run(&pm, &now, 0.1f, 20);                   /* then collapses */
    TCHECK(pm.fault == PM_FAULT_CRITICAL_LOW && !pm.relay_on && pm.m.cycles_total == 0,
           "pressurized system collapsing: CRITICAL_LOW before any start (fault=%d)", (int)pm.fault);
    TCHECK(pm.m.demand == PM_DEMAND_PIPE_BREAK, "demand PIPE_BREAK");
}

/* Filter, slope and plateau arithmetic. */
static void test_filters(void)
{
    pm_config_t c = cfg_fast();
    c.filter_alpha = 0.5f;
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 2.0f, true, now);
    TCHECK(pm.m.pressure_filtered_bar == 2.0f && pm.m.pressure_slope_bar_s == 0.0f, "first sample seeds the filter");
    now += 200; pm_update(&pm, 3.0f, true, now);
    TCHECK(fabsf(pm.m.pressure_filtered_bar - 2.5f) < 1e-6f && pm.m.pressure_bar == 3.0f, "EMA alpha 0.5: 2.0 -> 2.5");
    TCHECK(fabsf(pm.m.pressure_slope_bar_s - 2.5f) < 1e-4f, "slope = 0.5 bar / 0.2 s (%.3f)", pm.m.pressure_slope_bar_s);
    pm_update(&pm, 3.0f, true, now);            /* same timestamp: dt = 0 */
    TCHECK(isfinite(pm.m.pressure_slope_bar_s), "zero time step: slope stays finite");
    now += 200; pm_update(&pm, 2.75f, true, now);
    now += 200; pm_update(&pm, 2.75f, true, now);
    TCHECK(fabsf(pm.m.pressure_slope_bar_s) < 1e-3f, "constant input: slope returns to ~0 (%.4f)", pm.m.pressure_slope_bar_s);
}

/* Flow model: Q = k * sqrt(off - plateau) for HAND, volume integrates only
 * while the pump runs; k = 0 reports 0. */
static void test_flow_model(void)
{
    pm_config_t c = cfg_fast();
    c.flow_k_hand = 10.0f;
    c.drop_confirm_ms = 400;
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 3.0f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    run(&pm, &now, 1.5f, 1);                    /* drop begins */
    run(&pm, &now, 1.85f, 300);                 /* hand plateau, pump starts and runs */
    TCHECK(pm.m.demand == PM_DEMAND_HAND || pm.m.demand == PM_DEMAND_LEAK_SUSPECT || pm.fault != PM_FAULT_NONE,
           "hand plateau classified (demand=%d fault=%d)", (int)pm.m.demand, (int)pm.fault);
    float flExpect = 10.0f * sqrtf(3.5f - pm.m.plateau_bar);
    if (pm.relay_on && pm.m.demand == PM_DEMAND_HAND)
        TCHECK(fabsf(pm.m.est_flow_l_min - flExpect) < 0.01f, "flow = k*sqrt(dp) = %.2f l/min (got %.2f)",
               flExpect, pm.m.est_flow_l_min);
    TCHECK(pm.m.est_volume_l_total > 0.0f && fabsf(pm.m.est_volume_l_total - pm.m.est_volume_l_event) < 1e-3f,
           "volume integrates while pumping (%.2f l)", pm.m.est_volume_l_total);

    c.flow_k_hand = 0.0f;
    pm_init(&pm, &c); now = 1000;
    pm_update(&pm, 3.0f, true, now);
    pm_mode_set(&pm, PM_MODE_AUTO, now);
    run(&pm, &now, 1.5f, 1);
    run(&pm, &now, 1.85f, 40);
    TCHECK(pm.m.est_flow_l_min == 0.0f && pm.m.est_volume_l_total == 0.0f, "uncalibrated (k=0): flow and volume stay 0");
}

/* Anomaly score: the documented additive parts. */
static void test_anomaly_score(void)
{
    pm_config_t c = cfg_fast();
    pm_t pm; uint64_t now = 1000;
    pm_init(&pm, &c);
    pm_update(&pm, 3.0f, true, now);
    TCHECK(pm.m.anomaly_score == 0, "healthy: score 0");
    run(&pm, &now, 1.9f, 1);
    TCHECK(pm.m.anomaly_score == 5, "below ON: +5");
    run(&pm, &now, 0.2f, 1);
    TCHECK(pm.m.anomaly_score == 55, "below critical: +50 (score %u)", pm.m.anomaly_score);
    pm_request_on(&pm, 0, now);
    float p = 0.2f;
    for (int i = 0; i < 160; i++) { now += 200; p += 0.02f; pm_update(&pm, p, true, now); }
    /* 32 s running of 60 s max, event 32 s > unknown_max 20 s, pressure 3.4 bar.
     * (The score uses the run time of the previous tick, hence 32 s, not 31.) */
    TCHECK(pm.relay_on && pm.m.anomaly_score == 40, "long event +20, past half max runtime +20 (score %u)", pm.m.anomaly_score);
    TCHECK(pm.m.run_time_s == 32 && pm.m.remaining_s == 28, "run 32 s, remaining 28 s (%u/%u)",
           (unsigned)pm.m.run_time_s, (unsigned)pm.m.remaining_s);
}

int main(void)
{
    test_timed_on_at_ceiling();
    test_max_runtime_limits_kept();
    test_off_closes_open_event();
    test_start_history_ring();
    test_auto_start_guard();
    test_min_off_gate_auto();
    test_request_rules();
    test_off_deferral();
    test_fresh_timestamp_guard();
    test_sensor_fault();
    test_critical_low();
    test_filters();
    test_flow_model();
    test_anomaly_score();
    return tcheck_summary("pump_manager_edge");
}
