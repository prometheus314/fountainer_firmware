// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test von src/device/pump_task.c (Zyklus + Remote-Requests) mit der
 * echten Zustandsmaschine (pump_manager.c) und echten Datenpunkten
 * (datapoints.c + cJSON); HAL/Events/Logging/Alerts/Historie/Zeit sind
 * steuerbare Stubs (stubs_common.c). Prueft die Messkette, die die
 * Szenario-Tests NICHT abdecken: Sensor-Debounce (3 Fehlmessungen -> SENSOR-
 * Fault), Sprungfilter mit Re-Sync, Override Fon_Pressure_Manual/Value,
 * Kommando-/Ack-Datenpunkte, Relais-Fehlerflanke, Ueberdruck-Alert,
 * Druck-Historie (1 Hz), Sample-Log-Rate mit/ohne Session, Shutdown.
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
    TCHECK(g_stub.subs_n == 3, "init: 3 Event-Abos (SESSION_READY/LOST, LINK_STATE)");
    TCHECK(g_stub.calib_calls == 1 && fabsf(g_stub.calib_range - 34.47f) < 0.01f && g_stub.calib_scale == 1.0f,
           "init: Sensorkalibrierung aus Datenpunkten (Range 34.47 bar)");

    sensor(2500, 2.5f, true);
    cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Sensor_Voltage_mV) == 2500,
           "Zyklus: Druck/Spannung gespiegelt");
    TCHECK(DP_REF(Fon_Current_State) == 1 && DP_REF(Fon_Relay_Output) == 0 && !g_stub.relay_state,
           "Zyklus: MANUAL/IDLE -> dp_state Off, Relais aus");
    TCHECK(pump_state_get() == PM_STATE_IDLE && pump_idle_get(), "Snapshot: IDLE/idle");
    TCHECK(g_stub.ds_calls == 1 && g_stub.ds_last == 2.5f, "Zyklus: data_store DATA_PRESSURE");
    TCHECK(g_stub.publish_count[EVT_PUMP_STATE_CHANGED] == 1, "Zyklus: EVT_PUMP_STATE_CHANGED INIT->IDLE");
}

static void test_history_1hz(void)
{
    int h0 = g_stub.hist_calls;
    cycle(10);                                      /* 2.0 s */
    TCHECK(g_stub.hist_calls - h0 == 2, "Historie: genau 1 Sample pro Sekunde (%d in 2 s)", g_stub.hist_calls - h0);
    TCHECK(g_stub.hist_last_mbar == 2500 && g_stub.hist_last_status == PRESSURE_STATUS_VALID, "Historie: 2500 mbar VALID");
}

static void test_debounce_and_sensor_fault(void)
{
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(100, 0.1f, true);                        /* < PUMP_SENSOR_MIN_MV */
    cycle(2);
    TCHECK(DP_REF(Fon_Fault_Code) == 0 && fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f,
           "Debounce: 2 Fehlmessungen -> kein Fault, letzter guter Wert gehalten");
    TCHECK(DP_REF(Fon_Sensor_Err_Count) == err0 + 2, "Debounce: Fehlerzaehler +2");
    TCHECK(DP_REF(Fon_Sensor_Voltage_mV) == 2500, "Debounce: letzte echte Spannung bleibt");
    cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR && DP_REF(Fon_Current_State) == 5,
           "3. Fehlmessung -> SENSOR-Fault, dp_state Fault");
    TCHECK(g_stub.publish_count[EVT_PUMP_FAULT] == 1 && g_stub.publish_payload[0] == PM_FAULT_SENSOR,
           "SENSOR-Fault: EVT_PUMP_FAULT mit Code");
    TCHECK(g_stub.alert_calls == 1 && !strcmp(g_stub.alert_last_code, "pump_fault") && !strcmp(g_stub.alert_last_sev, "critical"),
           "SENSOR-Fault: Alert pump_fault/critical");
    cycle(5);
    TCHECK((g_stub.hist_last_status & PRESSURE_STATUS_SENSOR_ERROR) && (g_stub.hist_last_status & PRESSURE_STATUS_STALE)
           && g_stub.hist_last_mbar == 2500, "Historie bei Sensorfehler: SENSOR_ERROR|STALE, letzter guter Wert");

    /* Ack bei weiterhin defektem Sensor: abgelehnt. */
    TCHECK(ack() == PM_FAULT_SENSOR && DP_REF(Fon_Fault_Ack) == 0, "Ack mit defektem Sensor: abgelehnt, Ack-Punkt konsumiert");
    /* Sensor wieder gut -> Ack raeumt. */
    sensor(2500, 2.5f, true);
    cycle(3);
    TCHECK(ack() == 0 && g_stub.publish_count[EVT_PUMP_FAULT_CLEARED] == 1, "Ack mit gutem Sensor: Fault geloescht + Event");
    TCHECK(DP_REF(Fon_Current_State) == 1, "nach Ack: Off (MANUAL/IDLE)");
}

static void test_jump_filter(void)
{
    sensor(2500, 2.5f, true); cycle(3);
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(4000, 9.0f, true);                       /* Sprung > 5 bar */
    cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Sensor_Err_Count) == err0 + 1,
           "Sprungfilter: 2.5 -> 9.0 verworfen");
    TCHECK(strstr(g_stub.log_prev, "implausible") != NULL && strstr(g_stub.log_last, "read failed") != NULL,
           "Sprungfilter: Log 'implausible' + verworfenes Sample zaehlt als Fehlmessung");
    sensor(4100, 9.5f, true); cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "Sprungfilter: 2 verworfene Samples -> noch kein Fault");
    sensor(4000, 9.2f, true); cycle(1);
    /* Seit 07.11.2026: verworfene Sprung-Samples haben ein eigenes Debounce-
     * Limit (PUMP_JUMP_FAIL_LIMIT = 8 > Re-Sync bei 5) — ein echter
     * Pegelwechsel wird uebernommen, OHNE dass vorher SENSOR latcht
     * (vorher: Fault beim 3. Sample, Ack noetig). */
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "Sprungfilter: 3. verworfenes Sample latcht KEINEN SENSOR-Fault mehr");
    sensor(4000, 9.1f, true); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "Sprungfilter: 4 konsistente Samples noch verworfen, kein Fault");
    sensor(4000, 9.0f, true); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f, "Sprungfilter: 5. konsistentes Sample -> Re-Sync");
    TCHECK(strstr(g_stub.log_last, "re-sync") != NULL, "Re-Sync: Log");
    TCHECK(DP_REF(Fon_Fault_Code) == 0, "Re-Sync ohne Fault, kein Ack noetig");
    cycle(1);
    TCHECK(DP_REF(Fon_Fault_Code) == 0 && fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f,
           "nach Re-Sync: Folgesample auf neuem Niveau akzeptiert");

    /* Wechselnde Kandidaten setzen die Re-Sync-Zaehlung zurueck; nach
     * PUMP_JUMP_FAIL_LIMIT (8) verworfenen Samples ohne Konsistenz ist der
     * Sensor als defekt zu werten. */
    sensor(2500, 2.5f, true); cycle(2);             /* 9 -> 2.5, 2x       */
    sensor(500, 0.5f, true); cycle(2);              /* anderer Kandidat   */
    sensor(2500, 2.5f, true); cycle(3);             /* 7 Spruenge gesamt  */
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "Sprungfilter: Kandidatenwechsel -> kein Re-Sync, nach 7 Spruengen noch kein Fault");
    sensor(500, 0.5f, true); cycle(1);              /* 8. verworfenes Sample */
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR,
           "Sprungfilter: 8 inkonsistente Spruenge -> SENSOR-Fault (PUMP_JUMP_FAIL_LIMIT)");
    sensor(2500, 2.5f, true); cycle(5);             /* konsistent -> Re-Sync auf 2.5 */
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 2.5f) < 1e-6f, "Sprungfilter: 5x 2.5 in Folge -> Re-Sync auf 2.5");
    TCHECK(ack() == 0, "nach Re-Sync auf 2.5 bar: Ack raeumt den Fault");
    cycle(20);                                      /* EMA beruhigen */
}

static void test_override(void)
{
    uint32_t err0 = DP_REF(Fon_Sensor_Err_Count);
    sensor(0, 0.0f, false);                         /* HAL kaputt */
    override(true, 1.0f);
    cycle(6);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 1.0f) < 1e-6f && DP_REF(Fon_Fault_Code) == 0,
           "Override: Fon_Pressure_Value ersetzt den (defekten) Sensor");
    TCHECK(DP_REF(Fon_Sensor_Err_Count) == err0, "Override: keine Sensorfehler gezaehlt");
    TCHECK((g_stub.hist_last_status & PRESSURE_STATUS_MANUAL) && g_stub.hist_last_mbar == 1000,
           "Override: Historie MANUAL-Flag, 1000 mbar");
    override(true, 9.0f); cycle(1);
    TCHECK(fabsf(DP_REF(Fon_Current_Pressure) - 9.0f) < 1e-6f, "Override: Spruenge umgehen den Sprungfilter");
    override(true, 1.0f); cycle(15);
}

static void test_dp_commands_and_auto_cycle(void)
{
    /* Fon_Pump_Command=3 -> AUTO; bei 1.0 bar startet die Pumpe nach drop_confirm. */
    DP_REF(Fon_Pump_Command) = 3;
    cycle(1);
    TCHECK(DP_REF(Fon_Pump_Command) == 0, "Fon_Pump_Command konsumiert");
    TCHECK(DP_REF(Fon_Current_State) == 3, "AUTO -> dp_state Auto");
    cycle(5);                                       /* > 500 ms drop confirm */
    TCHECK(DP_REF(Fon_Relay_Output) == 1 && g_stub.relay_state && DP_REF(Fon_Current_State) == 2,
           "AUTO unter Min: Pumpe laeuft (Relais via HAL gesetzt, dp_state On)");
    TCHECK(g_stub.publish_count[EVT_PUMP_STATE_CHANGED] >= 3, "Zustandswechsel publiziert");

    /* Relais-Fehlerflanke: einmal ERROR, bei Erholung einmal INFO. */
    int rf0 = g_stub.emit_count_relay_fail;
    g_stub.relay_set_ret = false;
    cycle(3);
    TCHECK(g_stub.emit_count_relay_fail == rf0 + 1 && g_stub.emit_last_lvl != LOG_LEVEL_INFO,
           "Relais-Fehler: genau eine ERROR-Flanke in 3 Zyklen");
    g_stub.relay_set_ret = true;
    cycle(1);
    TCHECK(g_stub.emit_count_relay_fail == rf0 + 2 && g_stub.emit_last_args[1] == 1, "Relais erholt: INFO-Flanke (arg1=1)");

    /* Druck steigt ueber Max (Override 3.6) -> nach min_on (30 s) aus. */
    override(true, 3.6f);
    cycle(50);                                      /* 10 s */
    TCHECK(DP_REF(Fon_Relay_Output) == 1, "min_on: nach 11 s noch an");
    cycle(110);                                     /* 32 s gesamt */
    TCHECK(DP_REF(Fon_Relay_Output) == 0 && !g_stub.relay_state, "AUTO: ueber Max + min_on -> aus");
    TCHECK(DP_REF(Fon_Cycles_Total) == 1, "Fon_Cycles_Total 1");

    /* Ueberdruck-Alert (Alert_High 4.5): Flanke genau einmal. */
    int a0 = g_stub.alert_calls;
    override(true, 5.0f); cycle(40);
    TCHECK(g_stub.alert_calls == a0 + 1 && !strcmp(g_stub.alert_last_code, "over_pressure") && !strcmp(g_stub.alert_last_sev, "warning"),
           "Ueberdruck: ein over_pressure/warning Alert");
    override(true, 3.6f); cycle(40);
    override(true, 5.0f); cycle(40);
    TCHECK(g_stub.alert_calls == a0 + 2, "Ueberdruck: nach Unterschreiten (Hysterese 0.2) erneut");
    override(true, 3.6f); cycle(40);

    /* Fon_Pump_Command=4 -> MANUAL, dp_state Off. */
    DP_REF(Fon_Pump_Command) = 4; cycle(1);
    TCHECK(DP_REF(Fon_Current_State) == 1, "Fon_Pump_Command 4 -> MANUAL/Off");
    DP_REF(Fon_Pump_Command) = 9; cycle(1);
    TCHECK(DP_REF(Fon_Pump_Command) == 0 && strstr(g_stub.log_last, "refused") != NULL, "unbekanntes Fon_Pump_Command: konsumiert + refused");

    /* Event-Label: LOG_EVT_PM_LABEL nur bei Aenderung. */
    int l0 = g_stub.emit_count_label;
    DP_REF(Fon_Event_Label) = 2; cycle(3);
    TCHECK(g_stub.emit_count_label == l0 + 1, "Event-Label: genau ein LABEL-Record je Aenderung");
}

static void test_remote_requests(void)
{
    /* Nach dem AUTO-Zyklus: min_off (30 s) seit dem Aus muss vergangen sein. */
    override(true, 1.0f); cycle(200);               /* 40 s; MANUAL/IDLE */
    TCHECK(DP_REF(Fon_Current_State) == 1, "Vorbedingung: Off");
    TCHECK(pump_request_on(0), "pump_request_on(0) akzeptiert");
    cycle(1);
    TCHECK(DP_REF(Fon_Relay_Output) == 1 && g_stub.relay_state, "remote On: Relais an");
    override(true, 1.6f);                           /* Pumpe foerdert: Anstieg > Dry_Run_Min_Rise */
    /* Off waehrend min_on: wird AUFGESCHOBEN bis min_on abgelaufen ist. */
    TCHECK(pump_request_off(), "pump_request_off akzeptiert");
    cycle(5);
    TCHECK(DP_REF(Fon_Relay_Output) == 1, "Off vor min_on: Pumpe laeuft noch (Pumpenschutz)");
    cycle(160);                                     /* > 30 s */
    TCHECK(DP_REF(Fon_Relay_Output) == 0 && DP_REF(Fon_Fault_Code) == 0, "Off nach min_on: aus, kein Fault");
    TCHECK(pump_mode_set(PM_MODE_AUTO) && pump_mode_set(PM_MODE_MANUAL), "pump_mode_set AUTO/MANUAL");

    /* Session-Events: ohne Session INFO-Samples alle >= 30 s, mit Session
     * DEBUG-Samples im Fon_Report_Interval (10 s). */
    int s0 = g_stub.emit_count_sample;
    cycle(150);                                     /* 30 s ohne Session */
    int no_session = g_stub.emit_count_sample - s0;
    TCHECK(no_session <= 2 && g_stub.emit_last_lvl == LOG_LEVEL_INFO, "ohne Session: <=2 INFO-Samples in 30 s (%d)", no_session);
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    s0 = g_stub.emit_count_sample;
    cycle(150);
    int with_session = g_stub.emit_count_sample - s0;
    TCHECK(with_session == 3 && g_stub.emit_last_lvl == LOG_LEVEL_DEBUG, "mit Session: 3 DEBUG-Samples in 30 s (%d)", with_session);
    uint8_t poor = 1;
    stub_deliver(EVT_LINK_STATE_CHANGED, &poor, 1);
    s0 = g_stub.emit_count_sample;
    cycle(200);                                     /* 40 s, Rate halbiert -> 20 s */
    with_session = g_stub.emit_count_sample - s0;
    TCHECK(with_session == 2, "Link POOR: Rate halbiert (%d in 40 s)", with_session);
    stub_deliver(EVT_SESSION_LOST, NULL, 0);

    /* Fault im Funkloch wird beim Reconnect erneut gemeldet. */
    sensor(0, 0, false); override(false, 0); cycle(4);
    TCHECK(DP_REF(Fon_Fault_Code) == PM_FAULT_SENSOR, "Vorbedingung: SENSOR-Fault");
    int a0 = g_stub.alert_calls;
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    TCHECK(g_stub.alert_calls == a0 + 1 && !strcmp(g_stub.alert_last_code, "pump_fault"), "Reconnect: Fault-Alert erneut gesendet");
    sensor(2500, 2.5f, true); cycle(3); ack();
}

static void test_shutdown(void)
{
    override(true, 1.0f); cycle(200);
    TCHECK(pump_request_on(0), "Vorbedingung: Pumpe an");
    cycle(1);
    TCHECK(g_stub.relay_state, "Relais an");
    pump_task_shutdown();
    TCHECK(!g_stub.relay_state, "Shutdown: Relais sofort aus");
    cycle(2);
    TCHECK(!g_stub.relay_state && DP_REF(Fon_Relay_Output) == 0, "Shutdown: Zyklus haelt Relais aus");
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
