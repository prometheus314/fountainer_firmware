// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "pump_task.h"

#include "hal.h"
#include "data_store.h"
#include "datapoints.h"
#include "event_manager.h"
#include "logging.h"
#include "pressure_history.h"
#include "debug.h"
#include "fountain_proto.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include <math.h>

#define TAG "pump"

/* Sensor health: conversion must succeed AND the 0.5-V-based curve needs a
 * live signal (< 300 mV = broken wire/sensor; testbed idles at ~500 mV). */
#define PUMP_SENSOR_MIN_MV   300
/* Debounce: a SINGLE I2C glitch must not latch a sensor fault (it would
 * stop the plant until a manual ack) — only N consecutive bad readings
 * count as a broken sensor; single misses reuse the last good value. */
#define PUMP_SENSOR_FAIL_LIMIT 3
/* Plausibility: a >5-bar jump within one 200-ms cycle is physically
 * impossible for this plant — treat it as a bad reading (electrical
 * disturbance, e.g. pump inrush), counted into the debounce above. */
#define PUMP_MAX_JUMP_BAR      5.0f
/* Re-Sync (Bring-up 2026-09-21): der Sprungfilter darf sich nicht dauerhaft
 * festfahren, wenn der Druck WIRKLICH auf ein neues Niveau gesprungen ist
 * (Sensortausch, schnelle Anlagentransiente, Pruefstand). Liegen
 * PUMP_JUMP_RESYNC_N aufeinanderfolgende verworfene Messungen konsistent
 * (± PUMP_JUMP_CONSIST_BAR) auf demselben neuen Niveau, wird es als neue
 * Realitaet uebernommen; ein einzelner Glitch bleibt weiterhin draussen. */
#define PUMP_JUMP_RESYNC_N     5      /* ~1 s bei 200-ms-Zyklus */
#define PUMP_JUMP_CONSIST_BAR  1.0f
/* Verworfene Sprung-Samples sind MESSBARE, aber unplausible Werte — kein
 * toter Sensor. Sie zaehlen in den Debounce, aber mit eigenem Limit, das
 * groesser als PUMP_JUMP_RESYNC_N ist: ein echter Pegelwechsel wird so
 * per Re-Sync uebernommen, BEVOR ein SENSOR-Fault latcht (Befund Host-Test
 * 2026-11-07: mit dem Lese-Limit 3 war der Re-Sync nie ohne Fault
 * erreichbar). Springt der Wert dagegen wild zwischen inkonsistenten
 * Niveaus (Kandidatenwechsel setzt die Folge zurueck), latcht nach
 * PUMP_JUMP_FAIL_LIMIT Samples (~1.6 s) trotzdem SENSOR. */
#define PUMP_JUMP_FAIL_LIMIT   (PUMP_JUMP_RESYNC_N + PUMP_SENSOR_FAIL_LIMIT)
_Static_assert(PUMP_JUMP_FAIL_LIMIT > PUMP_JUMP_RESYNC_N,
               "Re-Sync muss vor dem Sprung-Fault erreichbar sein");

/* Consistent view of the pm for everything OUTSIDE the lock (mirroring,
 * events, alerts, probes): taken under the lock once per cycle. Probes read
 * single fields (written only by this task -> 32-bit reads are atomic);
 * the snapshot lags a request by at most one 200-ms cycle. */
typedef struct {
    pm_state_t   eState;
    pm_fault_t   eFault;
    bool         bRelay;
    bool         bIdle;
    uint8_t      ucDpState;
    pm_metrics_t stM;
} pump_snap_t;

static pm_t s_stPm;
static SemaphoreHandle_t s_hLock;      /* cycle vs. remote requests   */
static pump_snap_t s_stSnap;           /* last cycle's consistent view */
static uint32_t s_ulCyclesPerCfg;      /* config refresh divider      */
static uint64_t s_ullLastSampleMs;     /* 1-Hz time-series divider    */
static uint64_t s_ullLastHistMs;       /* 1-Hz Druck-Historien-Divider */
static pump_snap_t s_stPrevSnap;       /* previous cycle's snapshot (edges);
                                        * zero-init = INIT/NONE/no metrics */
static bool s_bOverPressure;           /* edge for the high alert     */
static bool s_bRelayFailed;            /* edge for the actuator error */
/* Reboot imminent (pump_task_shutdown): every further cycle forces the relay
 * OFF regardless of the state machine, so the pre-reboot relay-off cannot be
 * undone by the 200-ms cycle during the WLAN teardown. */
static volatile bool s_bShutdown;
static uint8_t s_ucPrevLabel;
static uint8_t s_ucSensorFails;        /* consecutive bad readings    */
static float s_flJumpPendingBar;       /* Anker des Re-Sync-Kandidaten */
static uint8_t s_ucJumpPending;        /* konsistente verworfene Folge */
static uint32_t s_ulSensorErrTotal;    /* cumulative, mirrors to a DP */
static float s_flLastGoodBar;          /* held during single misses   */
static bool s_bHaveGood;

/* Offline recorder / poor-link throttling (Link_Robustness_v1 §B1/B2):
 * with no session the time series is raised from DEBUG to INFO so the funk-
 * hole history lands in the log ring and gets backfilled via since_seq;
 * on a POOR (but connected) link the sample rate is halved instead. */
static volatile bool s_bSessionUp;
static volatile bool s_bLinkPoor;

/* fault_alert — device_alert for a latched fault: dry_run keeps its
 * established alert name, everything else surfaces as pump_fault with the code.
 *
 * Called by: pump_on_net_event (re-emit after reconnect), report_edges (edge)
 * Calls: fountain_proto_alert_send (enqueue only, never blocks on the socket)
 */
static void fault_alert(pm_fault_t eFault, const char *pstrMsg)
{
    fountain_proto_alert_send(eFault == PM_FAULT_DRY_RUN ? "dry_run" : "pump_fault",
                              "critical", "Fon_Fault_Code", (double)eFault, 0.0,
                              pstrMsg);
}

/* pump_on_net_event — event-bus subscriber: track session/link state for the
 * time-series throttling; re-emit a latched fault alert after a reconnect.
 *
 * Runs in the event-manager dispatch task. Reads s_stSnap.eFault lock-free
 * (single-writer field written by the pump task). fountain_proto_alert_send
 * only enqueues (does not block on the socket).
 * Called by: event bus (EVT_SESSION_READY, EVT_SESSION_LOST,
 *            EVT_LINK_STATE_CHANGED), subscribed in pump_task_init
 * Calls: fault_alert
 * Related: s_bSessionUp, s_bLinkPoor, pump_task_cycle sample logic
 */
static void pump_on_net_event(system_event_t eEvent, const void *pvData,
                              size_t szSize)
{
    switch (eEvent) {
    case EVT_SESSION_READY:
        s_bSessionUp = true;
        /* A fault latched inside a funk hole must ALERT, not just sit in
         * the log: re-emit the pending fault once the session is back. */
        if (s_stSnap.eFault != PM_FAULT_NONE)
            fault_alert(s_stSnap.eFault, "pump fault latched (re-emit after reconnect)");
        break;
    case EVT_SESSION_LOST:
        s_bSessionUp = false;
        break;
    case EVT_LINK_STATE_CHANGED:
        if (pvData && szSize >= 1)
            s_bLinkPoor = (*(const uint8_t *)pvData) != 0;
        break;
    default:
        break;
    }
}

/* now_ms — monotonic uptime in ms (esp_timer), the pump manager's time base.
 *
 * Called by: pump_task_cycle, pump_request_*, pump_mode_set
 */
static uint64_t now_ms(void) { return (uint64_t)(esp_timer_get_time() / 1000ULL); }

/* config_from_dps — build a pm_config_t from the Fon_* datapoints and push
 * the sensor curve into the HAL.
 *
 * Map the Fon_* datapoints into the pure config (times arrive in s/min/mbar).
 * Takes dp_lock for a coherent read of all fields. Also calls
 * hal_pressure_calibration_set with Fon_Sensor_Range_Bar/_Scale/_Offset.
 * Called by: pump_task_init, pump_task_cycle (once per second)
 * Calls: dp_lock/dp_unlock, hal_pressure_calibration_set
 * Related: pm_config_set, dp_constraints_ok (datapoints.c validates the ranges)
 */
static void config_from_dps(pm_config_t *c)
{
    dp_lock(portMAX_DELAY);
    c->on_bar             = DP_REF(Fon_Min_Pressure);
    c->off_bar            = DP_REF(Fon_Max_Pressure);
    c->critical_bar       = DP_REF(Fon_Alert_Low_Pressure);
    c->hand_min_bar       = DP_REF(Fon_Hand_Min_Pressure);
    c->hand_max_bar       = DP_REF(Fon_Hand_Max_Pressure);
    c->tank_min_bar       = DP_REF(Fon_Tank_Min_Pressure);
    c->tank_max_bar       = DP_REF(Fon_Tank_Max_Pressure);
    c->filter_alpha       = DP_REF(Fon_Filter_Alpha);
    c->stable_slope_bar_s = DP_REF(Fon_Stable_Slope);
    c->dry_min_rise_bar   = (float)DP_REF(Fon_Dry_Run_Min_Rise) / 1000.0f;
    c->flow_k_hand        = DP_REF(Fon_Flow_K_Hand);
    c->flow_k_tank        = DP_REF(Fon_Flow_K_Tank);
    c->drop_confirm_ms    = (uint32_t)DP_REF(Fon_Pressure_Drop_Rate);
    c->min_on_ms          = (uint32_t)DP_REF(Fon_Min_On_Time)  * 1000u;
    c->min_off_ms         = (uint32_t)DP_REF(Fon_Min_Off_Time) * 1000u;
    c->max_on_ms          = (uint32_t)DP_REF(Fon_Max_On_Time)  * 1000u;
    c->dry_detect_ms      = (uint32_t)DP_REF(Fon_Dry_Run_Detect_Time) * 1000u;
    c->recovery_timeout_ms= (uint32_t)DP_REF(Fon_Check_Valve_Timeout) * 1000u;
    c->hand_max_ms        = (uint32_t)DP_REF(Fon_Hand_Max_Duration)    * 60000u;
    c->tank_max_ms        = (uint32_t)DP_REF(Fon_Tank_Max_Duration)    * 60000u;
    c->unknown_max_ms     = (uint32_t)DP_REF(Fon_Unknown_Max_Duration) * 60000u;
    c->max_starts_per_hour= DP_REF(Fon_Max_Starts_Per_Hour);

    hal_pressure_calibration_set(DP_REF(Fon_Sensor_Range_Bar),
                                 DP_REF(Fon_Sensor_Scale),
                                 (int16_t)DP_REF(Fon_Sensor_Offset));
    dp_unlock();
}

/* pump_task_init — create the mutex, subscribe the net events, init the pm.
 *
 * Runs in main_init BEFORE the task_manager starts TM_TASK_PUMP (on_start is
 * NULL for that task, see task_table.c). false only if the mutex fails.
 * Called by: main_init (INIT_STEP, src/main/main.c)
 * Calls: event_manager_subscribe, config_from_dps, pm_init
 * Related: s_stPm, s_hLock
 */
bool pump_task_init(void)
{
    s_hLock = xSemaphoreCreateMutex();
    if (!s_hLock) return false;
    event_manager_subscribe(EVT_SESSION_READY,      pump_on_net_event);
    event_manager_subscribe(EVT_SESSION_LOST,       pump_on_net_event);
    event_manager_subscribe(EVT_LINK_STATE_CHANGED, pump_on_net_event);
    pm_config_t stCfg;
    config_from_dps(&stCfg);
    pm_init(&s_stPm, &stCfg);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "init (range=%.1f bar, on<%.2f off>%.2f)", stCfg.on_bar >= 0 ?
            DP_REF(Fon_Sensor_Range_Bar) : 0, stCfg.on_bar, stCfg.off_bar);
    return true;
}

/* report_edges — publish state/fault transitions, alerts, event summaries.
 *
 * Publish transitions + write the log records that need edge context.
 * Operates on the LOCKED snapshot only (never on the live pm).
 * State change -> EVT_PUMP_STATE_CHANGED; new fault -> EVT_PUMP_FAULT +
 * device_alert "dry_run"/"pump_fault" (critical); fault cleared ->
 * EVT_PUMP_FAULT_CLEARED; an event that closed this cycle (duration went
 * from >2 s to 0) -> LOG_EVT_PM_EVENT with the previous cycle's metrics.
 * Called by: pump_task_cycle
 * Calls: event_manager_publish, fault_alert, LOG_EMIT4
 * Related: s_stPrevSnap (previous cycle); consumers: logging bridge,
 *          canopen_task (EMCY), main status LED
 */
static void report_edges(const pump_snap_t *pstSnap)
{
    const pump_snap_t *pstPrev = &s_stPrevSnap;
    if (pstSnap->eState != pstPrev->eState) {
        evt_pump_state_t stEv = { .ucOld = (unsigned char)pstPrev->eState,
                                  .ucNew = (unsigned char)pstSnap->eState };
        event_manager_publish(EVT_PUMP_STATE_CHANGED, &stEv, sizeof(stEv));
    }
    if (pstSnap->eFault != pstPrev->eFault) {
        if (pstSnap->eFault != PM_FAULT_NONE) {
            uint8_t ucCode = (uint8_t)pstSnap->eFault;
            event_manager_publish(EVT_PUMP_FAULT, &ucCode, sizeof(ucCode));
            fault_alert(pstSnap->eFault, "pump fault latched");
        } else {
            event_manager_publish(EVT_PUMP_FAULT_CLEARED, NULL, 0);
        }
    }
    /* Event summary: the pure layer closed an event this cycle. */
    const pm_metrics_t *pstPrevM = &pstPrev->stM;
    if (pstPrevM->event_duration_ms && !pstSnap->stM.event_duration_ms &&
        pstPrevM->event_duration_ms > 2000) {
        LOG_EMIT4(LOG_LEVEL_INFO, LOG_MOD_PUMP, LOG_EVT_PM_EVENT,
                  pstPrevM->event_duration_ms / 1000,
                  (int32_t)(pstPrevM->event_min_bar * 1000.0f),
                  pstPrevM->demand,
                  (int32_t)(pstPrevM->est_volume_l_event * 10.0f),
                  "pm event summary");
    }
}

/* mirror_dps — copy the snapshot metrics into the Fon_* datapoints (under
 * dp_lock).
 *
 * Fon_Sensor_Voltage_mV keeps the last real reading on a failed measurement.
 * Also mirrors the cumulative sensor error counter and the HAL burst noise.
 * Called by: pump_task_cycle
 * Calls: dp_lock/dp_unlock, hal_pressure_noise_mv_get
 * Related: Fon_Current_Pressure, Fon_Current_State, Fon_Relay_Output,
 *          Fon_Run_Time, Fon_Remaining_Time, Fon_Cycles_Total,
 *          Fon_Pressure_Filtered/_Slope, Fon_Demand_State, Fon_Anomaly_Score,
 *          Fon_Event_Duration, Fon_Est_*, Fon_Fault_Code, Fon_Starts_Per_Hour,
 *          Fon_Sensor_Err_Count, Fon_Sensor_Noise_mV (reported via dp_report /
 *          CANopen TPDOs)
 */
static void mirror_dps(const pump_snap_t *pstSnap, uint32_t ulMv, bool bMeasOk)
{
    const pm_metrics_t *m = &pstSnap->stM;
    dp_lock(portMAX_DELAY);
    DP_REF(Fon_Current_Pressure)  = m->pressure_bar;
    if (bMeasOk)                           /* keep the last real reading */
        DP_REF(Fon_Sensor_Voltage_mV) = ulMv;
    DP_REF(Fon_Current_State)     = pstSnap->ucDpState;
    DP_REF(Fon_Relay_Output)      = pstSnap->bRelay ? 1 : 0;
    DP_REF(Fon_Run_Time)          = m->run_time_s;
    DP_REF(Fon_Remaining_Time)    = m->remaining_s;
    DP_REF(Fon_Cycles_Total)      = m->cycles_total;
    DP_REF(Fon_Pressure_Filtered) = m->pressure_filtered_bar;
    DP_REF(Fon_Pressure_Slope)    = m->pressure_slope_bar_s;
    DP_REF(Fon_Demand_State)      = (uint8_t)m->demand;
    DP_REF(Fon_Anomaly_Score)     = m->anomaly_score;
    DP_REF(Fon_Event_Duration)    = m->event_duration_ms / 1000;
    DP_REF(Fon_Est_Flow_L_Min)    = m->est_flow_l_min;
    DP_REF(Fon_Est_Volume_Total)  = m->est_volume_l_total;
    DP_REF(Fon_Fault_Code)        = (uint8_t)pstSnap->eFault;
    DP_REF(Fon_Starts_Per_Hour)   = m->starts_last_hour;
    DP_REF(Fon_Sensor_Err_Count)  = s_ulSensorErrTotal;
    DP_REF(Fon_Sensor_Noise_mV)   = hal_pressure_noise_mv_get();
    dp_unlock();
}

/* poll_command_dps — consume the write-and-clear command datapoints.
 *
 * Volatile command/label points, polled per cycle. Reads and clears
 * Fon_Fault_Ack / Fon_Pump_Command under dp_lock, then applies them to the
 * pm (caller holds s_hLock): Pump_Command 1=On 2=Off 3=Auto 4=Manual
 * 5=Restart (same semantics as the protocol commands; this is the CANopen /
 * dp_write control path), Fault_Ack=1 -> pm_fault_ack. A changed
 * Fon_Event_Label emits LOG_EVT_PM_LABEL (the label itself is not cleared).
 * Called by: pump_task_cycle (inside the s_hLock section)
 * Calls: pm_request_on/off/restart, pm_mode_set, pm_fault_ack
 * Related: od_write_cb (src/device/canopen_task.c) and dp_write both write
 *          these points via task_com_apply_dp_write
 */
static void poll_command_dps(uint64_t ullNow, bool bSensorOk)
{
    uint8_t ucAck, ucLabel, ucCmd;
    dp_lock(portMAX_DELAY);
    ucAck   = DP_REF(Fon_Fault_Ack);
    ucLabel = DP_REF(Fon_Event_Label);
    ucCmd   = DP_REF(Fon_Pump_Command);
    if (ucAck) DP_REF(Fon_Fault_Ack) = 0;
    if (ucCmd) DP_REF(Fon_Pump_Command) = 0;
    dp_unlock();

    if (ucCmd) {
        /* Same semantics as the protocol set_state/restart commands; the
         * pump manager applies its own rules (fault latch, min-off, ...). */
        bool bOk = false;
        switch (ucCmd) {
        case 1: bOk = pm_request_on(&s_stPm, 0, ullNow);              break;
        case 2: bOk = pm_request_off(&s_stPm, ullNow);                break;
        case 3: bOk = pm_mode_set(&s_stPm, PM_MODE_AUTO, ullNow);     break;
        case 4: bOk = pm_mode_set(&s_stPm, PM_MODE_MANUAL, ullNow);   break;
        case 5: bOk = pm_request_restart(&s_stPm, ullNow);            break;
        default: break;
        }
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "Fon_Pump_Command %u -> %s",
                ucCmd, bOk ? "accepted" : "refused");
    }

    if (ucAck) {
        bool bOk = pm_fault_ack(&s_stPm, bSensorOk, ullNow);
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "fault ack -> %s",
                bOk ? "cleared" : "refused");
    }
    if (ucLabel != s_ucPrevLabel) {
        s_ucPrevLabel = ucLabel;
        LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_PUMP, LOG_EVT_PM_LABEL,
                  ucLabel, 0, "manual event label");
    }
}

/* pump_task_cycle — the 200-ms control cycle (TM_TASK_PUMP, prio 6, core 1).
 *
 * 1. once per second: config_from_dps -> pm_config_set (under the lock)
 * 2. hal_pressure_read (4-sample burst); valid only if >= PUMP_SENSOR_MIN_MV
 * 3. Fon_Pressure_Manual override: Fon_Pressure_Value replaces the sensor
 * 4. jump filter (> PUMP_MAX_JUMP_BAR vs. last good) with re-sync after
 *    PUMP_JUMP_RESYNC_N consistent samples
 * 5. debounce: PUMP_SENSOR_FAIL_LIMIT consecutive misses -> sensor_ok=false
 *    (the pm then latches PM_FAULT_SENSOR); single misses hold the last good
 *    value. Each miss logs "pressure read failed (N consecutive)" (MEDIUM).
 *    Dropped jump samples use the larger PUMP_JUMP_FAIL_LIMIT so that a
 *    consistent new level re-syncs (step 4) before a fault latches.
 * 6. 1-Hz pressure history sample (status bits VALID/SENSOR_ERROR/STALE/
 *    MANUAL/OUT_OF_RANGE), even on sensor failure
 * 7. under s_hLock: fresh now_ms, pm_update, poll_command_dps, snapshot
 * 8. hal_relay_set(snapshot.relay) with edge-logged actuator failure
 *    (LOG_EVT_PM_RELAY_FAIL); legacy data_store mirror; mirror_dps;
 *    report_edges; over-pressure alert (edge, 0.2-bar hysteresis)
 * 9. PM_SAMPLE time series: DEBUG every Fon_Report_Interval s (x2 on a POOR
 *    link), INFO every >=30 s without a session (offline recorder)
 * Always ESP_OK; the task_table wrapper feeds WD_CH_PUMP after each cycle.
 * Called by: task_manager via task_table.c (TM_TASK_PUMP, 200 ms)
 * Calls: hal_pressure_read, pressure_history_add, pm_update, poll_command_dps,
 *        hal_relay_set, data_store_float_set, mirror_dps, report_edges,
 *        fault_alert, fountain_proto_alert_send, LOG_EMIT*
 * Related: s_stSnap (lock-free probes), WD_CH_PUMP, pump_request_* (same lock)
 */
esp_err_t pump_task_cycle(tm_task_ctx_t *pstCtx)
{
    (void)pstCtx;
    uint64_t ullNow = now_ms();

    /* Config + sensor curve refresh once per second (cheap DP reads). */
    if (++s_ulCyclesPerCfg >= 1000 / PUMP_TASK_PERIOD_MS) {
        s_ulCyclesPerCfg = 0;
        pm_config_t stCfg;
        config_from_dps(&stCfg);
        xSemaphoreTake(s_hLock, portMAX_DELAY);
        pm_config_set(&s_stPm, &stCfg);
        xSemaphoreGive(s_hLock);
    }

    float flBar = 0.0f;
    uint32_t ulMv = 0;
    bool bReadOk = hal_pressure_read(&ulMv, &flBar);
    bool bMeasOk = bReadOk && ulMv >= PUMP_SENSOR_MIN_MV;

    /* Pressure simulation override (Fon_Pressure_Manual): feed Fon_Pressure_Value
     * into the control chain instead of the sensor — run pressure scenarios
     * without the pump. The simulated reading is always valid and bypasses the
     * jump filter (its steps are intentional, not glitches). The hardware
     * voltage is still read and mirrored, so the real sensor stays observable. */
    bool bManual = DP_REF(Fon_Pressure_Manual) != 0;
    if (bManual) {
        flBar   = DP_REF(Fon_Pressure_Value);
        bMeasOk = true;
    }

    /* Jump filter (plan 5.2): physically impossible steps are glitches.
     * Mit Re-Sync: eine konsistente Folge auf neuem Niveau wird nach
     * PUMP_JUMP_RESYNC_N Samples als echter Pegelwechsel uebernommen. */
    if (!bManual && bMeasOk && s_bHaveGood &&
        fabsf(flBar - s_flLastGoodBar) > PUMP_MAX_JUMP_BAR) {
        if (s_ucJumpPending &&
            fabsf(flBar - s_flJumpPendingBar) <= PUMP_JUMP_CONSIST_BAR) {
            s_ucJumpPending++;
        } else {
            s_flJumpPendingBar = flBar;       /* neuer Kandidat/Anker */
            s_ucJumpPending = 1;
        }
        if (s_ucJumpPending >= PUMP_JUMP_RESYNC_N) {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "pressure level re-sync %.2f -> %.2f bar "
                    "(%u consistent samples)",
                    s_flLastGoodBar, flBar, (unsigned)s_ucJumpPending);
            s_ucJumpPending = 0;              /* Sample bleibt gueltig */
        } else {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "implausible pressure jump %.2f -> %.2f bar — sample dropped",
                    s_flLastGoodBar, flBar);
            bMeasOk = false;
        }
    } else {
        s_ucJumpPending = 0;   /* akzeptiertes/ungueltiges Sample bricht Folge */
    }

    /* Debounce (plan 3.1): a single glitch neither latches a fault nor
     * feeds garbage into the filters — hold the last good value; only
     * PUMP_SENSOR_FAIL_LIMIT consecutive misses report a broken sensor. */
    if (bMeasOk) {
        s_ucSensorFails = 0;
        s_flLastGoodBar = flBar;
        s_bHaveGood = true;
    } else {
        if (s_ucSensorFails < 255) s_ucSensorFails++;
        s_ulSensorErrTotal++;
        /* The first misses up to the fault limit, then every 300th
         * cycle (60 s) — a dead sensor must not flood ring and console. */
        if (s_ucSensorFails <= PUMP_SENSOR_FAIL_LIMIT || (s_ulSensorErrTotal % 300u) == 0u)
            logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG,
                    "pressure read failed (%u consecutive, %lu total)",
                    s_ucSensorFails, (unsigned long)s_ulSensorErrTotal);
    }
    /* Limit je nach Ursache: laufende Sprung-Folge (s_ucJumpPending > 0)
     * darf bis PUMP_JUMP_FAIL_LIMIT, ein echter Lesefehler nur bis
     * PUMP_SENSOR_FAIL_LIMIT. */
    uint8_t ucFailLimit = s_ucJumpPending ? PUMP_JUMP_FAIL_LIMIT
                                          : PUMP_SENSOR_FAIL_LIMIT;
    bool  bSensorOk = bMeasOk || s_ucSensorFails < ucFailLimit;
    float flUseBar  = bMeasOk ? flBar : (s_bHaveGood ? s_flLastGoodBar : 0.0f);

    /* 1-Hz-Druck-Historie (drucksensor_datenstruktur.md): jede Sekunde GENAU
     * ein Sample, auch bei Sensorfehler — der Status dokumentiert die Guete.
     * Getrennt vom Live-Datenpunkt (Entwurf §21) und von PM_SAMPLE. */
    if (ullNow - s_ullLastHistMs >= PRESSURE_HISTORY_INTERVAL_MS) {
        s_ullLastHistMs = ullNow;
        uint16_t usHistStatus;
        float    flHistBar;
        if (bManual) {
            flHistBar    = flBar;               /* = Fon_Pressure_Value */
            usHistStatus = PRESSURE_STATUS_VALID | PRESSURE_STATUS_MANUAL;
        } else if (bMeasOk) {
            flHistBar    = flBar;
            usHistStatus = PRESSURE_STATUS_VALID;
        } else {
            flHistBar    = s_bHaveGood ? s_flLastGoodBar : 0.0f;
            usHistStatus = PRESSURE_STATUS_SENSOR_ERROR |
                           (s_bHaveGood ? PRESSURE_STATUS_STALE : 0u);
        }
        if (flHistBar < 0.0f) {
            flHistBar = 0.0f;
            usHistStatus |= PRESSURE_STATUS_OUT_OF_RANGE;
        } else if (flHistBar > 65.535f) {
            flHistBar = 65.535f;
            usHistStatus |= PRESSURE_STATUS_OUT_OF_RANGE;
        }
        pressure_history_add((uint16_t)lroundf(flHistBar * 1000.0f), usHistStatus);
    }

    pump_snap_t stSnap;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    /* Zeitstempel ERST unter der Sperre ziehen: zwischen Zyklusanfang und
     * hier liegen ADC-Messung/Filter; ein Remote-Request (pump_request_on)
     * in diesem Fenster traegt ein juengeres now_ms() als das alte ullNow
     * -> pm_update saehe eine negative Laufzeit (s. run_ms in pump_manager). */
    ullNow = now_ms();
    s_stPrevSnap = s_stSnap;               /* edges in report_edges */
    pm_update(&s_stPm, flUseBar, bSensorOk, ullNow);
    poll_command_dps(ullNow, bSensorOk);
    /* Consistent view for everything below + for the lock-free probes. */
    stSnap.eState    = s_stPm.state;
    stSnap.eFault    = s_stPm.fault;
    stSnap.bRelay    = pm_relay_get(&s_stPm);
    if (s_bShutdown) stSnap.bRelay = false;   /* reboot pending: relay OFF */
    stSnap.bIdle     = pm_idle_get(&s_stPm);
    stSnap.ucDpState = pm_dp_state_get(&s_stPm);
    stSnap.stM       = s_stPm.m;
    s_stSnap = stSnap;
    xSemaphoreGive(s_hLock);

    /* Actuator check (plan 3.2): a failing relay write is an ERROR —
     * edge-triggered record + local log; recovery clears the edge. */
    if (!hal_relay_set(stSnap.bRelay)) {
        if (!s_bRelayFailed) {
            s_bRelayFailed = true;
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "ERROR: relay write failed (want %d)", (int)stSnap.bRelay);
            LOG_EMIT2(LOG_LEVEL_ERROR, LOG_MOD_PUMP, LOG_EVT_PM_RELAY_FAIL,
                      stSnap.bRelay, 0, "relay write failed");
        }
    } else if (s_bRelayFailed) {
        s_bRelayFailed = false;
        LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_PUMP, LOG_EVT_PM_RELAY_FAIL,
                  stSnap.bRelay, 1, "relay write recovered");
    }

    if (bMeasOk) data_store_float_set(DATA_PRESSURE, flBar);
    mirror_dps(&stSnap, ulMv, bMeasOk);
    report_edges(&stSnap);

    /* Over-pressure alert (edge-triggered, established name/severity). */
    float flHigh = DP_REF(Fon_Alert_High_Pressure);
    if (bSensorOk && flHigh > 0.0f) {
        if (stSnap.stM.pressure_filtered_bar > flHigh && !s_bOverPressure) {
            s_bOverPressure = true;
            fountain_proto_alert_send("over_pressure", "warning",
                                      "Fon_Current_Pressure",
                                      stSnap.stM.pressure_filtered_bar, flHigh,
                                      "pressure above alert threshold");
        } else if (stSnap.stM.pressure_filtered_bar < flHigh - 0.2f) {
            s_bOverPressure = false;
        }
    }

    /* Structured time series. Level/rate adapt to the link (§B1/B2):
     *   session up + link GOOD: DEBUG (opt-in via Log_Runtime_Level)
     *   session up + link POOR: DEBUG at half rate
     *   NO session (funk hole): INFO at >=30 s — the OFFLINE RECORDER:
     *   the history lands in the ring and is backfilled after reconnect. */
    uint32_t ulSampleS = DP_REF(Fon_Report_Interval);
    if (ulSampleS == 0) ulSampleS = 1;
    log_level_t eSampleLvl = LOG_LEVEL_DEBUG;
    if (!s_bSessionUp) {
        eSampleLvl = LOG_LEVEL_INFO;
        if (ulSampleS < 30) ulSampleS = 30;
    } else if (s_bLinkPoor) {
        ulSampleS *= 2;
    }
    if (ullNow - s_ullLastSampleMs >= (uint64_t)ulSampleS * 1000ULL) {
        s_ullLastSampleMs = ullNow;
        LOG_EMIT4(eSampleLvl, LOG_MOD_PUMP, LOG_EVT_PM_SAMPLE,
                  (int32_t)(stSnap.stM.pressure_filtered_bar * 1000.0f),
                  (int32_t)(stSnap.stM.pressure_slope_bar_s * 1000.0f),
                  ((int32_t)stSnap.eState << 8) | (int32_t)stSnap.stM.demand,
                  stSnap.stM.anomaly_score, NULL);
    }
    return ESP_OK;
}

/* ---- remote requests (WS/command context; serialized via the lock) ------ */

/* pump_request_on / pump_request_off / pump_request_restart / pump_mode_set —
 * thread-safe wrappers around the pure pm_request_x / pm_mode_set calls.
 *
 * Take s_hLock (blocking) and pass a FRESH now_ms(); the result lands in the
 * datapoints/events on the next 200-ms cycle. Return the pm's accept/refuse
 * verdict. Callers run in the WS client task (cloud command), the httpd task
 * (local maintenance session) or main's reboot path.
 * Called by: command_execute (src/device/command.c)
 * Calls: pm_request_on/off/restart, pm_mode_set
 * Related: pump_task_cycle (same lock), poll_command_dps (CAN/dp path)
 */
bool pump_request_on(uint32_t ulMaxDurationS)
{
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    bool bOk = pm_request_on(&s_stPm, ulMaxDurationS, now_ms());
    xSemaphoreGive(s_hLock);
    return bOk;
}

/* pump_request_off — thread-safe pm_request_off (see the group comment above).
 *
 * Always true; with the pump running the stop is deferred until min-on elapsed.
 * Called by: command_execute (CMD_RELAY_OFF, CMD_REBOOT)
 * Calls: pm_request_off
 */
bool pump_request_off(void)
{
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    bool bOk = pm_request_off(&s_stPm, now_ms());
    xSemaphoreGive(s_hLock);
    return bOk;
}

/* pump_request_restart — thread-safe pm_request_restart (see the group comment).
 *
 * false only while a fault is latched.
 * Called by: command_execute (CMD_RESTART)
 * Calls: pm_request_restart
 */
bool pump_request_restart(void)
{
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    bool bOk = pm_request_restart(&s_stPm, now_ms());
    xSemaphoreGive(s_hLock);
    return bOk;
}

/* pump_mode_set — thread-safe pm_mode_set (see the group comment above).
 *
 * Always true; the mode is a preference and is accepted in every state.
 * Called by: command_execute (CMD_AUTO, CMD_MANUAL)
 * Calls: pm_mode_set
 */
bool pump_mode_set(pm_mode_t eMode)
{
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    bool bOk = pm_mode_set(&s_stPm, eMode, now_ms());
    xSemaphoreGive(s_hLock);
    return bOk;
}

/* pump_state_get / pump_idle_get — lock-free probes.
 *
 * Lock-free probes: single fields of the cycle snapshot (32-bit reads are
 * atomic; written only by the pump task, at most one cycle stale).
 * pump_state_get feeds the protocol snapshot (task_com); pump_idle_get is
 * the power_mgmt "pump_idle" provider (main: glue_pump_idle) — true keeps
 * the device eligible for the LOW power mode.
 * Called by: task_com (pump_state_get), glue_pump_idle (src/main/main.c)
 *            -> power_mgmt_tick
 * Related: s_stSnap, pm_idle_get
 */
pm_state_t pump_state_get(void) { return s_stSnap.eState; }

/* pump_idle_get — lock-free "pump at rest" probe (see pump_state_get above).
 *
 * Called by: glue_pump_idle (src/main/main.c) -> power_mgmt_tick
 */
bool pump_idle_get(void) { return s_stSnap.bIdle; }

/* pump_task_shutdown — reboot imminent: latch "relay OFF" and switch it off now.
 *
 * Called from main's pre-reboot hook (system_reboot_deferred -> glue_pre_reboot)
 * BEFORE the WLAN teardown. Without this latch the 200-ms cycle re-applied the
 * state machine's relay decision during the ~1 s teardown, so for Network_Save
 * 2/4, trial rollback, watchdog and OTA reboots the SSR could still be ON at the
 * instant of esp_restart() (found 2026-11-04). Irreversible until reboot.
 * Called by: glue_pre_reboot (main.c)
 * Calls: hal_relay_set
 * Related: s_bShutdown, pump_task_cycle (relay application)
 */
void pump_task_shutdown(void)
{
    s_bShutdown = true;
    hal_relay_set(false);
}
