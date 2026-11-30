// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/pump_task.c (cycle + remote requests) with the
 * real state machine (pump_manager.c) and real datapoints
 * (datapoints.c + cJSON); HAL/events/logging/alerts/history/time are
 * controllable stubs (stubs_common.c). Checks the measurement chain that
 * the scenario tests do NOT cover: sensor debounce (3 failed readings ->
 * SENSOR fault), jump filter with re-sync, override Fon_Pressure_Manual/
 * Value, command/ack datapoints, relay failure edge, over-pressure alert,
 * pressure history (1 Hz), sample log rate with/without session, shutdown.
 */
#include <math.h>
#include <string.h>
#include "tcheck.h"
#include "datapoints.h"
#include "pump_task.h"
#include "stubs_common.h"
#include "logging.h"
#include "pressure_history.h"

static void cycle(int n)
{
    for (int i = 0; i < n; i++) {
        g_mock_time_us += PUMP_TASK_PERIOD_MS * 1000LL;
        pump_task_cycle(NULL);
    }
}
static void sensor(uint32_t mv, float bar, bool ok)
{
    g_stub.pressure_mv = mv; g_stub.pressure_bar = bar; g_stub.pressure_read_ret = ok;
}
static void override(bool on, float bar)
{
    DP_REF(Fon_Pressure_Manual) = on ? 1 : 0; DP_REF(Fon_Pressure_Value) = bar;
}
static int ack(void) { DP_REF(Fon_Fault_Ack) = 1; cycle(1); return DP_REF(Fon_Fault_Code); }

static void test_init_and_measure(void)
{
    TCHECK(pump_task_init(), "pump_task_init");
    TCHECK(g_stub.subs_n == 3, "init: 3 event subscriptions (SESSION_READY/LOST, LINK_STATE)");
    TCHECK(g_stub.calib_calls == 1 && fabsf(g_stub.calib_range - 34.47f) < 0.01f && g_stub.calib_scale == 1.0f,
           "init: sensor calibration from datapoints (range 34.47 bar)");

    sensor(2500, 2.5f, true);
    cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Sensor_Voltage_mV) == 2500,
           "cycle: pressure/voltage mirrored");
    TCHECK(DP_REF(Fon_Current_State) == 1 && DP_REF(Fon_Relay_Output) == 0 && !g_stub.relay_state,
           "cycle: MANUAL/IDLE -> dp_state Off, relay off");
    TCHECK(pump_state_get() == PM_STATE_IDLE && pump_idle_get(), "snapshot: IDLE/idle");
    TCHECK(g_stub.ds_calls == 1 && g_stub.ds_last == 2.5f, "cycle: data_store DATA_PRESSURE");
    TCHECK(g_stub.publish_count[EVT_PUMP_STATE_CHANGED] == 1, "cycle: EVT_PUMP_STATE_CHANGED INIT->IDLE");
}

static void test_history_1hz(void)
{
    int h0 = g_stub.hist_calls;
    cycle(10);                                      /* 2.0 s */
    TCHECK(g_stub.hist_calls - h0 == 2, "history: exactly 1 sample per second (%d in 2 s)", g_stub.hist_calls - h0);
    TCHECK(g_stub.hist_last_mbar == 2500 && g_stub.hist_last_status == PRESSURE_STATUS_VALID, "history: 2500 mbar VALID");
}

static void test_debounce_and_sensor_fault(void)
{
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(100, 0.1f, true);                        /* < PUMP_SENSOR_MIN_MV */
    cycle(2);
    TCHECK(DP_REF(Fon_Fault_Code) == 0 && fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f,
           "debounce: 2 failed readings -> no fault, last good value held");
    TCHECK(DP_REF(Fon_Sensor_Err_Count) == err0 + 2, "debounce: error counter +2");
    TCHECK(DP_REF(Fon_Sensor_Voltage_mV) == 2500, "debounce: last real voltage stays");
    cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR && DP_REF(Fon_Current_State) == 5,
           "3rd failed reading -> SENSOR fault, dp_state Fault");
    TCHECK(g_stub.publish_count[EVT_PUMP_FAULT] == 1 && g_stub.publish_payload[0] == PM_FAULT_SENSOR,
           "SENSOR fault: EVT_PUMP_FAULT with code");
    TCHECK(g_stub.alert_calls == 1 && !strcmp(g_stub.alert_last_code, "pump_fault") && !strcmp(g_stub.alert_last_sev, "critical"),
           "SENSOR fault: alert pump_fault/critical");
    cycle(5);
    TCHECK((g_stub.hist_last_status & PRESSURE_STATUS_SENSOR_ERROR) && (g_stub.hist_last_status & PRESSURE_STATUS_STALE)
           && g_stub.hist_last_mbar == 2500, "history on sensor error: SENSOR_ERROR|STALE, last good value");

    /* Ack while the sensor is still broken: rejected. */
    TCHECK(ack() == PM_FAULT_SENSOR && DP_REF(Fon_Fault_Ack) == 0, "ack with broken sensor: rejected, ack point consumed");
    /* Sensor good again -> ack clears. */
    sensor(2500, 2.5f, true);
    cycle(3);
    TCHECK(ack() == 0 && g_stub.publish_count[EVT_PUMP_FAULT_CLEARED] == 1, "ack with good sensor: fault cleared + event");
    TCHECK(DP_REF(Fon_Current_State) == 1, "after ack: Off (MANUAL/IDLE)");
}

static void test_jump_filter(void)
{
    sensor(2500, 2.5f, true); cycle(3);
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(4000, 9.0f, true);                       /* jump > 5 bar */
    cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Sensor_Err_Count) == err0 + 1,
           "jump filter: 2.5 -> 9.0 dropped");
    TCHECK(strstr(g_stub.log_prev, "implausible") != NULL && strstr(g_stub.log_last, "read failed") != NULL,
           "jump filter: log 'implausible' + dropped sample counts as a failed reading");
    sensor(4100, 9.5f, true); cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "jump filter: 2 dropped samples -> no fault yet");
    sensor(4000, 9.2f, true); cycle(1);
    /* Dropped jump samples have their own debounce limit
     * (PUMP_JUMP_FAIL_LIMIT = 8 > re-sync at 5) — a real level change is
     * accepted WITHOUT SENSOR latching first (before: fault on the 3rd
     * sample, ack needed). */
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "jump filter: 3rd dropped sample no longer latches a SENSOR fault");
    sensor(4000, 9.1f, true); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "jump filter: 4 consistent samples still dropped, no fault");
    sensor(4000, 9.0f, true); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f, "jump filter: 5th consistent sample -> re-sync");
    TCHECK(strstr(g_stub.log_last, "re-sync") != NULL, "re-sync: log");
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "re-sync without fault, no ack needed");
    cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == 0 && fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f,
           "after re-sync: next sample at the new level accepted");

    /* Changing candidates reset the re-sync count; after
     * PUMP_JUMP_FAIL_LIMIT (8) dropped samples without consistency the
     * sensor counts as broken. */
    sensor(2500, 2.5f, true); cycle(2);             /* 9 -> 2.5, 2x       */
    sensor(500, 0.5f, true); cycle(2);              /* other candidate    */
    sensor(2500, 2.5f, true); cycle(3);             /* 7 jumps in total   */
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "jump filter: candidate change -> no re-sync, no fault yet after 7 jumps");
    sensor(500, 0.5f, true); cycle(1);              /* 8th dropped sample */
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR,
           "jump filter: 8 inconsistent jumps -> SENSOR fault (PUMP_JUMP_FAIL_LIMIT)");
    sensor(2500, 2.5f, true); cycle(5);             /* consistent -> re-sync to 2.5 */
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f, "jump filter: 5x 2.5 in a row -> re-sync to 2.5");
    TCHECK(ack() == 0, "after re-sync to 2.5 bar: ack clears the fault");
    cycle(20);                                      /* let the EMA settle */
}

static void test_override(void)
{
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(0, 0.0f, false);                         /* HAL broken */
    override(true, 1.0f);
    cycle(6);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 1.0f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "override: Fon_Pressure_Value replaces the (broken) sensor");
    TCHECK(DP_REF(Fon_Sensor_Err_Count) == err0, "override: no sensor errors counted");
    TCHECK((g_stub.hist_last_status & PRESSURE_STATUS_MANUAL) && g_stub.hist_last_mbar == 1000,
           "override: history MANUAL flag, 1000 mbar");
    override(true, 9.0f); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f, "override: jumps bypass the jump filter");
    override(true, 1.0f); cycle(15);
}

static void test_dp_commands_and_auto_cycle(void)
{
    /* Fon_Pump_Command=3 -> AUTO; at 1.0 bar the pump starts after drop_confirm. */
    DP_REF(Fon_Pump_Command) = 3;
    cycle(1);
    TCHECK(DP_REF(Fon_Pump_Command) == 0, "Fon_Pump_Command consumed");
    TCHECK(DP_REF(Fon_Current_State) == 3, "AUTO -> dp_state Auto");
    cycle(5);                                       /* > 500 ms drop confirm */
    TCHECK(DP_REF(Fon_Relay_Output) == 1 && g_stub.relay_state && DP_REF(Fon_Current_State) == 2,
           "AUTO below min: pump runs (relay set via HAL, dp_state On)");
    TCHECK(g_stub.publish_count[EVT_PUMP_STATE_CHANGED] >= 3, "state changes published");

    /* Relay failure edge: ERROR once, INFO once on recovery. */
    int rf0 = g_stub.emit_count_relay_fail;
    g_stub.relay_set_ret = false;
    cycle(3);
    TCHECK(g_stub.emit_count_relay_fail == rf0 + 1 && g_stub.emit_last_lvl != LOG_LEVEL_INFO,
           "relay failure: exactly one ERROR edge in 3 cycles");
    g_stub.relay_set_ret = true;
    cycle(1);
    TCHECK(g_stub.emit_count_relay_fail == rf0 + 2 && g_stub.emit_last_args[1] == 1, "relay recovered: INFO edge (arg1=1)");

    /* Pressure rises above max (override 3.6) -> off after min_on (30 s). */
    override(true, 3.6f);
    cycle(50);                                      /* 10 s */
    TCHECK(DP_REF(Fon_Relay_Output) == 1, "min_on: still on after 11 s");
    cycle(110);                                     /* 32 s in total */
    TCHECK(DP_REF(Fon_Relay_Output) == 0 && !g_stub.relay_state, "AUTO: above max + min_on -> off");
    TCHECK(DP_REF(Fon_Cycles_Total) == 1, "Fon_Cycles_Total 1");

    /* Over-pressure alert (Alert_High 4.5): edge exactly once. */
    int a0 = g_stub.alert_calls;
    override(true, 5.0f); cycle(40);
    TCHECK(g_stub.alert_calls == a0 + 1 && !strcmp(g_stub.alert_last_code, "over_pressure") && !strcmp(g_stub.alert_last_sev, "warning"),
           "over-pressure: one over_pressure/warning alert");
    override(true, 3.6f); cycle(40);
    override(true, 5.0f); cycle(40);
    TCHECK(g_stub.alert_calls == a0 + 2, "over-pressure: again after falling below (hysteresis 0.2)");
    override(true, 3.6f); cycle(40);

    /* Fon_Pump_Command=4 -> MANUAL, dp_state Off. */
    DP_REF(Fon_Pump_Command) = 4; cycle(1);
    TCHECK(DP_REF(Fon_Current_State) == 1, "Fon_Pump_Command 4 -> MANUAL/Off");
    DP_REF(Fon_Pump_Command) = 9; cycle(1);
    TCHECK(DP_REF(Fon_Pump_Command) == 0 && strstr(g_stub.log_last, "refused") != NULL, "unknown Fon_Pump_Command: consumed + refused");

    /* Event label: LOG_EVT_PM_LABEL only on change. */
    int l0 = g_stub.emit_count_label;
    DP_REF(Fon_Event_Label) = 2; cycle(3);
    TCHECK(g_stub.emit_count_label == l0 + 1, "event label: exactly one LABEL record per change");
}

static void test_remote_requests(void)
{
    /* After the AUTO cycle: min_off (30 s) since switch-off must have elapsed. */
    override(true, 1.0f); cycle(200);               /* 40 s; MANUAL/IDLE */
    TCHECK(DP_REF(Fon_Current_State) == 1, "precondition: Off");
    TCHECK(pump_request_on(0), "pump_request_on(0) accepted");
    cycle(1);
    TCHECK(DP_REF(Fon_Relay_Output) == 1 && g_stub.relay_state, "remote On: relay on");
    override(true, 1.6f);                           /* pump delivers: rise > Dry_Run_Min_Rise */
    /* Off during min_on: DEFERRED until min_on has elapsed. */
    TCHECK(pump_request_off(), "pump_request_off accepted");
    cycle(5);
    TCHECK(DP_REF(Fon_Relay_Output) == 1, "Off before min_on: pump still running (pump protection)");
    cycle(160);                                     /* > 30 s */
    TCHECK(DP_REF(Fon_Relay_Output) == 0 && DP_REF(Fon_Fault_Code) == 0, "Off after min_on: off, no fault");
    TCHECK(pump_mode_set(PM_MODE_AUTO) && pump_mode_set(PM_MODE_MANUAL), "pump_mode_set AUTO/MANUAL");

    /* Session events: without a session INFO samples every >= 30 s, with a
     * session DEBUG samples at Fon_Report_Interval (10 s). */
    int s0 = g_stub.emit_count_sample;
    cycle(150);                                     /* 30 s without session */
    int no_session = g_stub.emit_count_sample - s0;
    TCHECK(no_session <= 2 && g_stub.emit_last_lvl == LOG_LEVEL_INFO, "without session: <=2 INFO samples in 30 s (%d)", no_session);
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    s0 = g_stub.emit_count_sample;
    cycle(150);
    int with_session = g_stub.emit_count_sample - s0;
    TCHECK(with_session == 3 && g_stub.emit_last_lvl == LOG_LEVEL_DEBUG, "with session: 3 DEBUG samples in 30 s (%d)", with_session);
    uint8_t poor = 1;
    stub_deliver(EVT_LINK_STATE_CHANGED, &poor, 1);
    s0 = g_stub.emit_count_sample;
    cycle(200);                                     /* 40 s, rate halved -> 20 s */
    with_session = g_stub.emit_count_sample - s0;
    TCHECK(with_session == 2, "link POOR: rate halved (%d in 40 s)", with_session);
    stub_deliver(EVT_SESSION_LOST, NULL, 0);

    /* A fault during a link outage is reported again on reconnect. */
    sensor(0, 0, false); override(false, 0); cycle(4);
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR, "precondition: SENSOR fault");
    int a0 = g_stub.alert_calls;
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    TCHECK(g_stub.alert_calls == a0 + 1 && !strcmp(g_stub.alert_last_code, "pump_fault"), "reconnect: fault alert sent again");
    sensor(2500, 2.5f, true); cycle(3); ack();
}

static void test_shutdown(void)
{
    override(true, 1.0f); cycle(200);
    TCHECK(pump_request_on(0), "precondition: pump on");
    cycle(1);
    TCHECK(g_stub.relay_state, "relay on");
    pump_task_shutdown();
    TCHECK(!g_stub.relay_state, "shutdown: relay off immediately");
    cycle(2);
    TCHECK(!g_stub.relay_state && DP_REF(Fon_Relay_Output) == 0, "shutdown: cycle keeps the relay off");
}

int main(void)
{
    stub_reset();
    dp_init(NULL);
    test_init_and_measure();
    test_history_1hz();
    test_debounce_and_sensor_fault();
    test_jump_filter();
    test_override();
    test_dp_commands_and_auto_cycle();
    test_remote_requests();
    test_shutdown();
    return tcheck_summary("pump_task");
}
