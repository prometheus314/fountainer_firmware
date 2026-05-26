// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "pump_manager.h"

#include <math.h>
#include <string.h>

/* Protocol dp_state values (spec §5.2). */
#define PM_DP_INIT    0
#define PM_DP_OFF     1
#define PM_DP_ON      2
#define PM_DP_AUTO    3
#define PM_DP_MANUAL  4
#define PM_DP_FAULT   5

/* =============================================================
 * pump_manager.c — PURE pump state machine (see pump_manager.h).
 *
 * No I/O, no RTOS, no datapoints: pump_task.c feeds pm_update() every
 * 200 ms with (pressure, sensor_ok, now_ms) and applies pm->relay_on;
 * the command module / CAN path call pm_request_* / pm_mode_set /
 * pm_fault_ack under pump_task's mutex. Host test:
 * test/host/test_pump_manager.c compiles this file directly.
 *
 * Safety invariants kept here: the relay is forced OFF in every
 * non-RUNNING state branch and on every latched fault; faults latch
 * until pm_fault_ack; min-on/min-off/max-on/dry-run/starts-per-hour
 * are enforced in pm_update regardless of mode.
 * ============================================================= */

/* ---------------------------------------------------------------- helpers */

/* enter_state — transition to eNew and stamp state_enter_ms (no-op if same).
 *
 * Called by: latch_fault, pm_update, pm_request_on/off/restart, pm_fault_ack
 */
static void enter_state(pm_t *pm, pm_state_t eNew, uint64_t ullNow)
{
    if (pm->state == eNew) return;
    pm->state = eNew;
    pm->state_enter_ms = ullNow;
}

/* latch_fault — latch eFault, force the relay OFF and enter PM_STATE_FAULT.
 *
 * Stamps pump_stop_ms if the pump was running (so min-off applies after the
 * ack). The fault stays until pm_fault_ack(); the state switch handles the
 * rest (relay stays off in FAULT).
 * Called by: pm_update (sensor, critical-low, max-runtime, dry-run,
 *            too-many-starts)
 * Related: pm_fault_ack, pm_fault_t, DP_REF(Fon_Fault_Code) (mirrored by
 *          pump_task), EVT_PUMP_FAULT / device_alert (pump_task report_edges)
 */
static void latch_fault(pm_t *pm, pm_fault_t eFault, uint64_t ullNow)
{
    bool bWasOn = pm->relay_on;
    pm->fault = eFault;
    pm->relay_on = false;
    if (bWasOn || pm->pump_start_ms > pm->pump_stop_ms)
        pm->pump_stop_ms = ullNow;
    enter_state(pm, PM_STATE_FAULT, ullNow);
}

/* pump_on — switch the relay on: stamp start time/pressure, count the start.
 *
 * start_bar is the dry-run reference: it starts at the filtered pressure
 * at switch-on and is pulled DOWN to the lowest filtered value seen while
 * running (see pm_update), so the required rise is measured from the
 * trough, not from the EMA-lagged start value (Befund Host-Test
 * 2026-11-07: a shallow hand draw whose plateau sits just below the lagged
 * start pressure latched DRY_RUN although the pump had lifted the pressure
 * by 0.4 bar from its trough). The start timestamp enters the
 * PM_START_HISTORY ring for the starts-per-hour guard.
 * Called by: pm_update (STARTING -> RUNNING), pm_request_on
 * Related: pump_off, starts_in_last_hour, m.cycles_total
 */
static void pump_on(pm_t *pm, uint64_t ullNow)
{
    pm->relay_on = true;
    pm->pump_start_ms = ullNow;
    pm->start_bar = pm->m.pressure_filtered_bar;
    pm->m.cycles_total++;
    pm->starts_ms[pm->starts_idx] = ullNow;
    pm->starts_idx = (pm->starts_idx + 1) % PM_START_HISTORY;
}

/* pump_off — switch the relay off, stamp stop time, clear a manual deadline.
 *
 * Called by: pm_update (RUNNING -> RECOVERING), pm_request_restart
 * Related: pump_on, min_off_ms gate in STARTING/LOCKOUT/pm_request_on
 */
static void pump_off(pm_t *pm, uint64_t ullNow)
{
    pm->relay_on = false;
    pm->pump_stop_ms = ullNow;
    pm->manual_until_ms = 0;
}

/* Laufzeit seit pump_on() OHNE Unterlauf: Remote-Requests (pm_request_on aus
 * dem Kommando-Kontext) stempeln pump_start_ms mit einem FRISCHEREN now_ms()
 * als das ullNow, das der laufende pump_task-Zyklus am Zyklusanfang gezogen
 * hat. Die naive Differenz lief dann vorzeichenlos ueber (~2^64 ms) und der
 * Max-Runtime-Schutz latchte sofort beim Einschalten (Befund Stresstest
 * 2026-09-23, Web/C++-Pfad; CAN-Pfad laeuft im Zyklus und war nie betroffen). */
/* run_ms — milliseconds since pump_start_ms, clamped at 0 (see above).
 *
 * Called by: pm_update (global protections, RUNNING, metrics epilogue)
 */
static uint64_t run_ms(const pm_t *pm, uint64_t ullNow)
{
    return ullNow > pm->pump_start_ms ? ullNow - pm->pump_start_ms : 0;
}

/* starts_in_last_hour — count start timestamps within the last 3600 s.
 *
 * Scans the PM_START_HISTORY ring (16 entries; 0 = unused slot). A start
 * stamped at exactly 0 ms would be ignored (never happens on hardware).
 * Called by: pm_update (STARTING guard, metrics), pm_request_on
 * Related: cfg.max_starts_per_hour, PM_FAULT_TOO_MANY_STARTS
 */
static uint8_t starts_in_last_hour(const pm_t *pm, uint64_t ullNow)
{
    uint8_t ucN = 0;
    for (int i = 0; i < PM_START_HISTORY; i++)
        if (pm->starts_ms[i] && ullNow - pm->starts_ms[i] <= 3600000ULL) ucN++;
    return ucN;
}

/* event_begin — open a demand event: reset duration/min/max/plateau/volume to
 * the current filtered pressure.
 *
 * An "event" spans from the confirmed pressure drop (or a manual on) to the
 * end of RECOVERING; pump_task logs a summary when it closes.
 * Called by: pm_update (IDLE -> PRESSURE_DROP), pm_request_on
 * Related: event_end, event_update, LOG_EVT_PM_EVENT (pump_task)
 */
static void event_begin(pm_t *pm, uint64_t ullNow)
{
    pm->event_start_ms = ullNow;
    pm->m.event_duration_ms = 0;
    pm->m.event_start_bar = pm->m.pressure_filtered_bar;
    pm->m.event_min_bar = pm->m.pressure_filtered_bar;
    pm->m.plateau_bar = pm->m.pressure_filtered_bar;
    pm->m.est_volume_l_event = 0.0f;
}

/* event_end — close the demand event (duration 0, demand NONE, flow 0).
 *
 * event_min/max/start_bar and est_volume_l_event are left as-is so pump_task
 * can still read them for the summary record of the previous cycle.
 * Called by: pm_update (PRESSURE_DROP aborts, RECOVERING -> LOCKOUT),
 *            pm_fault_ack
 */
static void event_end(pm_t *pm)
{
    pm->event_start_ms = 0;
    pm->m.event_duration_ms = 0;
    pm->m.demand = PM_DEMAND_NONE;
    pm->m.est_flow_l_min = 0.0f;
}

/* classify_demand — PIPE_BREAK / HAND / TANK / UNKNOWN from the plateau.
 *
 * Demand classification from the stable-phase plateau (work package §12).
 * PIPE_BREAK is decided on the FILTERED pressure vs. critical_bar; the band
 * tests use plateau_bar. Hand band is checked before tank band (overlap ->
 * HAND wins).
 * Called by: pm_update (PRESSURE_DROP confirm, RUNNING in AUTO)
 * Related: cfg.hand_min/max and tank_min/max bands (Fon_Hand_* and Fon_Tank_*)
 */
static pm_demand_t classify_demand(const pm_t *pm)
{
    const pm_config_t *c = &pm->cfg;
    float p = pm->m.plateau_bar;

    if (pm->m.pressure_filtered_bar < c->critical_bar) return PM_DEMAND_PIPE_BREAK;
    if (p >= c->hand_min_bar && p <= c->hand_max_bar)  return PM_DEMAND_HAND;
    if (p >= c->tank_min_bar && p <= c->tank_max_bar)  return PM_DEMAND_TANK;
    return PM_DEMAND_UNKNOWN;
}

/* anomaly_score — additive, explainable 0..195 score from current metrics.
 *
 * Explainable anomaly score (thresholds relative to the config): +5 below ON,
 * +50 below critical, +20/+40 for long events, +20 past half max runtime,
 * +30 too many starts, +30 leak suspect.
 * Called by: pm_update (metrics epilogue)
 * Related: m.anomaly_score -> DP_REF(Fon_Anomaly_Score), LOG_EVT_PM_SAMPLE
 */
static uint16_t anomaly_score(const pm_t *pm)
{
    const pm_config_t *c = &pm->cfg;
    const pm_metrics_t *m = &pm->m;
    uint16_t usScore = 0;

    if (m->pressure_filtered_bar < c->on_bar)          usScore += 5;
    if (m->pressure_filtered_bar < c->critical_bar)    usScore += 50;
    if (m->event_duration_ms > c->unknown_max_ms)      usScore += 20;
    if (m->event_duration_ms > 2 * c->unknown_max_ms)  usScore += 40;
    if (pm->relay_on && m->run_time_s * 1000ULL > (uint64_t)c->max_on_ms / 2)
        usScore += 20;
    if (m->starts_last_hour > c->max_starts_per_hour)  usScore += 30;
    if (m->demand == PM_DEMAND_LEAK_SUSPECT)           usScore += 30;
    return usScore;
}

/* flow_estimate — l/min from the plateau: Q = k * sqrt(off_bar - plateau).
 *
 * Calibrated flow model Q = k*sqrt(dp); k = 0 -> honest 0 (uncalibrated).
 * Only HAND/TANK demands have a k (Fon_Flow_K_Hand/_Tank); anything else = 0.
 * Called by: event_update
 * Related: m.est_flow_l_min, m.est_volume_l_*
 */
static float flow_estimate(const pm_t *pm)
{
    float flK;
    switch (pm->m.demand) {
    case PM_DEMAND_HAND: flK = pm->cfg.flow_k_hand; break;
    case PM_DEMAND_TANK: flK = pm->cfg.flow_k_tank; break;
    default: return 0.0f;
    }
    float flDp = pm->cfg.off_bar - pm->m.plateau_bar;
    if (flK <= 0.0f || flDp <= 0.0f) return 0.0f;
    return flK * sqrtf(flDp);
}

/* -------------------------------------------------------------- filtering */

/* filters_update — EMA filter, slope (bar/s) and stable-phase plateau EMA.
 *
 * First call (last_update_ms == 0) seeds the filter with the raw value.
 * Slope = delta of the filtered value per elapsed second; the plateau EMA
 * (0.9/0.1) only advances during an open event while |slope| is below
 * cfg.stable_slope_bar_s.
 * Called by: pm_update (first step of every tick)
 * Related: cfg.filter_alpha (Fon_Filter_Alpha), m.pressure_filtered_bar,
 *          m.pressure_slope_bar_s, m.plateau_bar
 */
static void filters_update(pm_t *pm, float flBar, uint64_t ullNow)
{
    pm->m.pressure_bar = flBar;

    if (pm->last_update_ms == 0) {
        pm->m.pressure_filtered_bar = flBar;
        pm->last_filtered_bar = flBar;
        pm->m.pressure_slope_bar_s = 0.0f;
        return;
    }
    float flA = pm->cfg.filter_alpha;
    pm->m.pressure_filtered_bar =
        flA * flBar + (1.0f - flA) * pm->m.pressure_filtered_bar;

    float flDtS = (float)(ullNow - pm->last_update_ms) / 1000.0f;
    if (flDtS > 0.001f)
        pm->m.pressure_slope_bar_s =
            (pm->m.pressure_filtered_bar - pm->last_filtered_bar) / flDtS;
    pm->last_filtered_bar = pm->m.pressure_filtered_bar;

    /* Plateau: EMA of the pressure during stable phases (event tracking). */
    if (pm->event_start_ms &&
        fabsf(pm->m.pressure_slope_bar_s) < pm->cfg.stable_slope_bar_s)
        pm->m.plateau_bar = 0.9f * pm->m.plateau_bar +
                            0.1f * pm->m.pressure_filtered_bar;
}

/* event_update — per-tick event bookkeeping: duration, min/max, flow, volume.
 *
 * No-op without an open event. Volume integrates flow (l/min) over the tick
 * interval only while the relay is on and the flow model is calibrated.
 * Called by: pm_update (after filters_update)
 * Calls: flow_estimate
 * Related: m.event_*, m.est_volume_l_event/_total
 */
static void event_update(pm_t *pm, uint64_t ullNow)
{
    if (!pm->event_start_ms) return;
    float p = pm->m.pressure_filtered_bar;
    pm->m.event_duration_ms = (uint32_t)(ullNow - pm->event_start_ms);
    if (p < pm->m.event_min_bar) pm->m.event_min_bar = p;

    /* Volume integration only while pumping and calibrated. */
    pm->m.est_flow_l_min = flow_estimate(pm);
    if (pm->relay_on && pm->m.est_flow_l_min > 0.0f && pm->last_update_ms) {
        float flDl = pm->m.est_flow_l_min *
                     (float)(ullNow - pm->last_update_ms) / 60000.0f;
        pm->m.est_volume_l_event += flDl;
        pm->m.est_volume_l_total += flDl;
    }
}

/* ------------------------------------------------------------------- API */

/* pm_init — zero the instance, copy the config, start in INIT / MANUAL.
 *
 * INIT leaves to IDLE on the first tick with a healthy sensor. MANUAL is the
 * legacy default: the pump stays passive until a set_state Auto/On arrives.
 * Called by: pump_task_init (src/device/pump_task.c), host test
 * Related: pm_config_set
 */
void pm_init(pm_t *pm, const pm_config_t *cfg)
{
    memset(pm, 0, sizeof(*pm));
    pm->cfg = *cfg;
    pm->state = PM_STATE_INIT;
    pm->mode = PM_MODE_MANUAL;    /* legacy default: passive until commanded */
}

/* pm_config_set — replace the thresholds/timings (takes effect next tick).
 *
 * Called by: pump_task_cycle once per second (config_from_dps, under the lock)
 * Related: pm_config_t, Fon_* datapoints
 */
void pm_config_set(pm_t *pm, const pm_config_t *cfg) { pm->cfg = *cfg; }

/* min_off_elapsed — the minimum pause since the last stop has passed (or the
 * pump never stopped). Shared gate of START_PENDING, LOCKOUT and pm_request_on.
 */
static bool min_off_elapsed(const pm_t *pm, uint64_t ullNow)
{
    return pm->pump_stop_ms == 0 || ullNow - pm->pump_stop_ms >= pm->cfg.min_off_ms;
}

/* stop_to_recovering — pump OFF and into RECOVERING (AUTO off threshold,
 * MANUAL duration elapsed, restart request).
 * Calls: pump_off, enter_state
 */
static void stop_to_recovering(pm_t *pm, uint64_t ullNow)
{
    pump_off(pm, ullNow);
    enter_state(pm, PM_STATE_RECOVERING, ullNow);
}

/* pm_update — one control tick: filters, global protections, state machine,
 * metrics.
 *
 * Order: filters_update -> event_update -> global protections (unless already
 * in FAULT): sensor fault latches immediately; while the relay is on, a drop
 * below critical (from a pressurized start) latches CRITICAL_LOW, runtime >=
 * max_on_ms (or the 15-min manual ceiling during a timed-on) latches
 * MAX_RUNTIME, and no rise of dry_min_rise_bar after dry_detect_ms latches
 * DRY_RUN. Then the state switch: INIT (relay off, -> IDLE on sensor ok),
 * IDLE (AUTO + below ON -> PRESSURE_DROP), PRESSURE_DROP (confirm window,
 * classify, PIPE_BREAK fault or -> STARTING), STARTING (starts/hour guard,
 * min-off -> RUNNING or LOCKOUT), RUNNING (AUTO: stop above OFF after min-on;
 * MANUAL: stop at the manual deadline after min-on), RECOVERING (stable or
 * timeout -> LOCKOUT), LOCKOUT (min-off -> IDLE), FAULT (relay off, latched).
 * Epilogue: starts_last_hour, anomaly_score, run_time_s / remaining_s.
 * Pure; the caller (pump_task) holds its mutex and applies pm->relay_on.
 * Called by: pump_task_cycle (200 ms), test_pump_manager.c
 * Calls: filters_update, event_update, latch_fault, enter_state, pump_on,
 *        pump_off, classify_demand, starts_in_last_hour, anomaly_score
 * Related: pm_request_*, pm_fault_ack, pm_relay_get
 */
void pm_update(pm_t *pm, float flBar, bool bSensorOk, uint64_t ullNow)
{
    const pm_config_t *c = &pm->cfg;

    filters_update(pm, flBar, ullNow);
    event_update(pm, ullNow);

    /* Global protections (any state except an already latched fault). */
    if (pm->state != PM_STATE_FAULT) {
        if (!bSensorOk) {
            pm->m.demand = PM_DEMAND_SENSOR_FAULT;
            latch_fault(pm, PM_FAULT_SENSOR, ullNow);
        } else if (pm->relay_on) {
            uint64_t ullRun = run_ms(pm, ullNow);
            /* Max-Runtime-Fault-Schwelle: bei AKTIVEM Timed-On (MANUAL mit
             * Deadline) gilt das Manual-Ceiling statt max_on_ms — die
             * Deadline-Abschaltung (Timed-Off, s. RUNNING/MANUAL) feuert
             * dann VOR dem Fault, auch wenn Dauer > Fon_Max_On_Time.
             * AUTO und unbegrenztes manuelles On behalten max_on_ms. */
            uint64_t ullMaxRunMs =
                (pm->mode == PM_MODE_MANUAL && pm->manual_until_ms)
                    ? (uint64_t)PM_MANUAL_MAX_ON_S * 1000ULL
                    : c->max_on_ms;
            /* Trockenlauf-Referenz nachfuehren: der Anstieg wird vom
             * tiefsten Punkt seit dem Start gemessen (s. pump_on). Ein
             * trockener Lauf hebt den Druck nie — weder vom Start- noch vom
             * Tiefstwert aus — der Schutz bleibt damit unveraendert scharf. */
            if (pm->m.pressure_filtered_bar < pm->start_bar)
                pm->start_bar = pm->m.pressure_filtered_bar;
            if (pm->m.pressure_filtered_bar < c->critical_bar &&
                pm->m.event_start_bar >= c->critical_bar) {
                pm->m.demand = PM_DEMAND_PIPE_BREAK;
                latch_fault(pm, PM_FAULT_CRITICAL_LOW, ullNow);
            } else if (ullRun >= ullMaxRunMs &&
                       !(pm->mode == PM_MODE_MANUAL && pm->manual_until_ms &&
                         ullNow >= pm->manual_until_ms && ullRun >= c->min_on_ms)) {
                /* Not for a timed-on whose deadline is due in this very tick:
                 * the RUNNING/MANUAL branch below switches it off cleanly. A
                 * duration of exactly PM_MANUAL_MAX_ON_S (or one clamped to
                 * it) reaches deadline and ceiling together and used to latch
                 * MAX_RUNTIME instead of ending in the normal timed-off. */
                latch_fault(pm, PM_FAULT_MAX_RUNTIME, ullNow);
            } else if (ullRun >= c->dry_detect_ms &&
                       pm->m.pressure_filtered_bar - pm->start_bar <
                           c->dry_min_rise_bar) {
                latch_fault(pm, PM_FAULT_DRY_RUN, ullNow);
            }
        }
    }

    switch (pm->state) {

    case PM_STATE_INIT:
        pm->relay_on = false;
        if (bSensorOk) enter_state(pm, PM_STATE_IDLE, ullNow);
        break;

    case PM_STATE_IDLE:
        pm->relay_on = false;
        if (pm->mode == PM_MODE_AUTO &&
            pm->m.pressure_filtered_bar < c->on_bar) {
            event_begin(pm, ullNow);
            enter_state(pm, PM_STATE_PRESSURE_DROP, ullNow);
        }
        break;

    case PM_STATE_PRESSURE_DROP:
        pm->relay_on = false;
        if (pm->mode != PM_MODE_AUTO) {           /* mode changed mid-drop */
            event_end(pm);
            enter_state(pm, PM_STATE_IDLE, ullNow);
            break;
        }
        if (pm->m.pressure_filtered_bar >= c->on_bar) {
            event_end(pm);                        /* brief dip only        */
            enter_state(pm, PM_STATE_IDLE, ullNow);
            break;
        }
        if (ullNow - pm->state_enter_ms >= c->drop_confirm_ms) {
            pm->m.demand = classify_demand(pm);
            /* PIPE_BREAK only counts as a fault when the system WAS
             * pressurized before the drop — a system that simply starts
             * empty (testbed, first fill) must be allowed to pump up
             * (the dry-run guard still protects the well). */
            if (pm->m.demand == PM_DEMAND_PIPE_BREAK &&
                pm->m.event_start_bar >= c->critical_bar) {
                latch_fault(pm, PM_FAULT_CRITICAL_LOW, ullNow);
            } else {
                enter_state(pm, PM_STATE_STARTING, ullNow);
            }
        }
        break;

    case PM_STATE_STARTING: {
        /* Starts-per-hour guard BEFORE switching on (short-cycle = leak or
         * broken check valve). */
        uint8_t ucStarts = starts_in_last_hour(pm, ullNow);
        if (ucStarts >= c->max_starts_per_hour) {
            latch_fault(pm, PM_FAULT_TOO_MANY_STARTS, ullNow);
            break;
        }
        if (min_off_elapsed(pm, ullNow)) {
            pump_on(pm, ullNow);
            enter_state(pm, PM_STATE_RUNNING, ullNow);
        } else {
            enter_state(pm, PM_STATE_LOCKOUT, ullNow);   /* wait out min-off */
        }
        break;
    }

    case PM_STATE_RUNNING: {
        pm->relay_on = true;
        uint64_t ullRun = run_ms(pm, ullNow);

        if (pm->mode == PM_MODE_AUTO) {
            pm->m.demand = classify_demand(pm);
            /* Demand running too long -> leak suspicion (kept running until
             * a hard limit hits; the score and log surface it). */
            uint32_t ulLimit =
                pm->m.demand == PM_DEMAND_HAND ? c->hand_max_ms :
                pm->m.demand == PM_DEMAND_TANK ? c->tank_max_ms :
                                                 c->unknown_max_ms;
            if (pm->m.event_duration_ms > ulLimit)
                pm->m.demand = PM_DEMAND_LEAK_SUSPECT;

            if (pm->m.pressure_filtered_bar >= c->off_bar &&
                ullRun >= c->min_on_ms)
                stop_to_recovering(pm, ullNow);
        } else {
            /* MANUAL: duration timer (turn_on_duration); pressure does not
             * stop the pump — the global protections above still do. */
            if (pm->manual_until_ms && ullNow >= pm->manual_until_ms &&
                ullRun >= c->min_on_ms)
                stop_to_recovering(pm, ullNow);
        }
        break;
    }

    case PM_STATE_RECOVERING:
        pm->relay_on = false;
        /* Stable again (or waited long enough) -> close the event. */
        if ((pm->m.pressure_filtered_bar >= c->on_bar &&
             fabsf(pm->m.pressure_slope_bar_s) < c->stable_slope_bar_s) ||
            ullNow - pm->state_enter_ms >= c->recovery_timeout_ms) {
            event_end(pm);
            enter_state(pm, PM_STATE_LOCKOUT, ullNow);
        }
        break;

    case PM_STATE_LOCKOUT:
        pm->relay_on = false;
        if (min_off_elapsed(pm, ullNow))
            enter_state(pm, PM_STATE_IDLE, ullNow);
        break;

    case PM_STATE_FAULT:
        pm->relay_on = false;          /* latched; pm_fault_ack() releases */
        break;
    }

    /* Metrics epilogue. */
    pm->m.starts_last_hour = starts_in_last_hour(pm, ullNow);
    pm->m.anomaly_score = anomaly_score(pm);
    if (pm->relay_on) {
        uint32_t ulRunS = (uint32_t)(run_ms(pm, ullNow) / 1000ULL);
        uint64_t ullCapMs = c->max_on_ms;
        if (pm->mode == PM_MODE_MANUAL && pm->manual_until_ms > pm->pump_start_ms) {
            /* Aktives Timed-On: Restzeit bezieht sich auf die GEWUENSCHTE
             * Dauer (entkoppelt von max_on_ms; die Dauer ist bereits beim
             * Request auf PM_MANUAL_MAX_ON_S geclampt) — sonst wuerde ein
             * 10-min-Timed-On bei Fon_Max_On_Time (5 min) gedeckelt. */
            ullCapMs = pm->manual_until_ms - pm->pump_start_ms;
        }
        uint32_t ulCapS = (uint32_t)(ullCapMs / 1000ULL);
        pm->m.run_time_s  = ulRunS;
        pm->m.remaining_s = ulCapS > ulRunS ? ulCapS - ulRunS : 0;
    } else {
        pm->m.run_time_s = 0;
        pm->m.remaining_s = 0;
    }
    pm->last_update_ms = ullNow;
}

/* ---- remote requests ---------------------------------------------------- */

/* pm_request_on — set_state On / turn_on_duration: start now in MANUAL mode.
 *
 * Refused (false) in FAULT or INIT, at/above the OFF threshold, inside the
 * min-off pause, or when the starts/hour budget is used up. Otherwise:
 * mode=MANUAL, deadline = now + duration (clamped to PM_MANUAL_MAX_ON_S;
 * 0 = unlimited, then max_on_ms applies), open an event if none, pump_on if
 * not already running, state RUNNING. Called from the command/WS context
 * with a FRESH now_ms (see run_ms for the underflow guard).
 * Called by: pump_request_on (src/device/pump_task.c, under the lock),
 *            poll_command_dps (Fon_Pump_Command=1, in the cycle)
 * Calls: starts_in_last_hour, event_begin, pump_on, enter_state
 * Related: pm_request_off, PM_MANUAL_MAX_ON_S
 */
bool pm_request_on(pm_t *pm, uint32_t ulDurationS, uint64_t ullNow)
{
    if (pm->state == PM_STATE_FAULT || pm->state == PM_STATE_INIT) return false;
    /* Legacy rule: never start above the OFF threshold. */
    if (pm->m.pressure_filtered_bar >= pm->cfg.off_bar) return false;
    /* Respect the minimum pause (pump protection) even on manual requests. */
    if (!min_off_elapsed(pm, ullNow)) return false;
    if (starts_in_last_hour(pm, ullNow) >= pm->cfg.max_starts_per_hour)
        return false;

    pm->mode = PM_MODE_MANUAL;
    /* Timed-On hart auf das Manual-Ceiling clampen (15 min); 0 = unbegrenzt
     * (wie set_state On) bleibt unveraendert und unterliegt max_on_ms. */
    if (ulDurationS > PM_MANUAL_MAX_ON_S) ulDurationS = PM_MANUAL_MAX_ON_S;
    pm->manual_until_ms = ulDurationS ? ullNow + (uint64_t)ulDurationS * 1000ULL : 0;
    if (!pm->event_start_ms) event_begin(pm, ullNow);
    if (!pm->relay_on) pump_on(pm, ullNow);
    enter_state(pm, PM_STATE_RUNNING, ullNow);
    return true;
}

/* pm_request_off — set_state Off: MANUAL mode, stop (honouring min-on).
 *
 * Always returns true. In FAULT only the mode is pre-selected (fault stays
 * latched). With the relay on, the stop is deferred via manual_until_ms =
 * max(now, start + min_on_ms) and executed by pm_update's RUNNING/MANUAL
 * branch (the pump therefore keeps running up to min_on_ms after an Off!).
 * With the relay off: state IDLE immediately.
 * Called by: pump_request_off (command Off, reboot), poll_command_dps (2)
 * Related: pm_update RUNNING branch, PM_MANUAL deadline semantics
 */
bool pm_request_off(pm_t *pm, uint64_t ullNow)
{
    pm->mode = PM_MODE_MANUAL;
    /* In FAULT the mode is only PRE-SELECTED: the fault stays latched (the
     * relay is already off) so the operator can pick a safe target BEFORE
     * acknowledging — otherwise the ack would drop into IDLE and, in AUTO
     * with low pressure, restart the pump instantly. */
    if (pm->state == PM_STATE_FAULT) return true;
    if (pm->relay_on) {
        /* Minimum on-time still applies: defer the stop to the state
         * machine via a "duration reached" deadline. */
        uint64_t ullMinOffAt = pm->pump_start_ms + pm->cfg.min_on_ms;
        pm->manual_until_ms = ullNow > ullMinOffAt ? ullNow : ullMinOffAt;
    } else {
        /* A demand event still open (PRESSURE_DROP, STARTING, RECOVERING)
         * ends here: MANUAL/IDLE has no path that would close it, so its
         * duration and the anomaly score would keep growing forever. */
        if (pm->event_start_ms) event_end(pm);
        enter_state(pm, PM_STATE_IDLE, ullNow);
    }
    return true;
}

/* pm_request_restart — "restart": off now, then the normal RECOVERING ->
 * LOCKOUT -> IDLE path re-arms in the current mode.
 *
 * Refused only in FAULT. Does NOT enforce min_on_ms (immediate pump_off).
 * In MANUAL mode nothing restarts the pump afterwards (IDLE waits for a
 * command); in AUTO a low pressure re-triggers the cycle.
 * Called by: pump_request_restart (command "restart"), poll_command_dps (5)
 * Calls: pump_off, enter_state
 */
bool pm_request_restart(pm_t *pm, uint64_t ullNow)
{
    /* Off -> (min pause) -> on again, in the CURRENT mode. */
    if (pm->state == PM_STATE_FAULT) return false;
    if (pm->relay_on) stop_to_recovering(pm, ullNow);
    return true;
}

/* pm_mode_set — set_state Auto/Manual: change the mode preference.
 *
 * Always true. Switching to MANUAL while running clears a timed deadline
 * ("keep running until told off"); switching to AUTO while running lets the
 * OFF threshold stop the pump. The state itself is untouched (a PRESSURE_DROP
 * in progress is aborted by pm_update when the mode leaves AUTO).
 * Called by: pump_mode_set (commands Auto/Manual), poll_command_dps (3/4)
 */
bool pm_mode_set(pm_t *pm, pm_mode_t eMode, uint64_t ullNow)
{
    /* Allowed in every state incl. FAULT: the mode is only a preference. In
     * FAULT the relay is off and the fault stays latched (state untouched),
     * so pre-selecting Manual here lets a later ack drop into IDLE WITHOUT an
     * unintended restart. Only the relay-side effect is gated on !FAULT. */
    pm->mode = eMode;
    if (pm->state != PM_STATE_FAULT && eMode == PM_MODE_MANUAL && pm->relay_on)
        pm->manual_until_ms = 0;          /* keep running until told off  */
    (void)ullNow;
    return true;
}

/* pm_fault_ack — clear a latched fault (needs a healthy sensor) -> IDLE.
 *
 * false if not in FAULT or the sensor is still bad. Ends the event; in AUTO
 * with low pressure the next tick starts a new PRESSURE_DROP cycle (hence
 * the "pre-select Manual before ack" advice in pm_request_off/pm_mode_set).
 * Called by: poll_command_dps (Fon_Fault_Ack=1, src/device/pump_task.c)
 * Related: latch_fault, EVT_PUMP_FAULT_CLEARED (pump_task report_edges)
 */
bool pm_fault_ack(pm_t *pm, bool bSensorOk, uint64_t ullNow)
{
    if (pm->state != PM_STATE_FAULT) return false;
    if (!bSensorOk) return false;
    pm->fault = PM_FAULT_NONE;
    event_end(pm);
    pm->m.demand = PM_DEMAND_NONE;
    enter_state(pm, PM_STATE_IDLE, ullNow);
    return true;
}

/* ---- outputs ------------------------------------------------------------ */

/* pm_relay_get — the relay decision of the last tick (pump_task applies it
 * via hal_relay_set).
 * Called by: pump_task_cycle (snapshot)
 */
bool pm_relay_get(const pm_t *pm) { return pm->relay_on; }

/* pm_dp_state_get — map (state, mode, relay) onto the wire Fon_Current_State
 * enum: INIT 0, FAULT 5, running pump 2 (On), otherwise AUTO 3 / OFF 1.
 * Called by: pump_task_cycle (snapshot) -> DP_REF(Fon_Current_State)
 * Related: dp_state_t (datapoints.h), PM_DP_* defines above
 */
uint8_t pm_dp_state_get(const pm_t *pm)
{
    switch (pm->state) {
    case PM_STATE_INIT:     return PM_DP_INIT;
    case PM_STATE_FAULT:    return PM_DP_FAULT;
    case PM_STATE_STARTING:
    case PM_STATE_RUNNING:  return pm->relay_on ? PM_DP_ON :
                                   (pm->mode == PM_MODE_AUTO ? PM_DP_AUTO
                                                             : PM_DP_OFF);
    default:
        return pm->mode == PM_MODE_AUTO ? PM_DP_AUTO : PM_DP_OFF;
    }
}

/* pm_idle_get — "pump at rest" probe for power_mgmt: relay off AND state in
 * {IDLE, LOCKOUT, FAULT}. PRESSURE_DROP/STARTING/RECOVERING count as busy.
 * Called by: pump_task_cycle (snapshot) -> pump_idle_get -> glue_pump_idle
 */
bool pm_idle_get(const pm_t *pm)
{
    return !pm->relay_on &&
           (pm->state == PM_STATE_IDLE || pm->state == PM_STATE_LOCKOUT ||
            pm->state == PM_STATE_FAULT);
}
