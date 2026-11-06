// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * pump_scenarios — Druckszenarien fuer die Pumpen-Zustandsmaschine (pump_
 * manager) in reinem C, ohne RTOS/HAL. Spiegelt die Szenarien des CLI-
 * Simulators (simulator/) als deterministisches Kurvenmodell:
 * Normal, Fehler 1 (zu wenig Druck/Foerderleistung), Fehler 2 (periodischer
 * Druckabfall -> zu viele Starts), Fehler 3 (Pumpe tot -> Trockenlauf) plus
 * Rohrbruch, Leck, Sensorausfall, Handentnahme, Ueberdruck, Timed-On.
 *
 * Der Treiber ps_run() fuettert pm_update() im 200-ms-Raster mit den
 * Firmware-Defaults (Fon_* aus dp_list.def) und liefert ein Ergebnis, das
 * gegen die Erwartung des Szenarios geprueft wird. Wird sowohl vom Host-Test
 * (test/host/test_pump_scenarios.c, gcc) als auch vom On-Target-Selbsttest
 * (src/selftest/selftest.c, nur mit FW_SELFTEST) benutzt.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pump_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PS_TICK_MS 200u   /* = PUMP_TASK_PERIOD_MS */

/* Kurvenmodell (mbar, s). 0 = Merkmal aus. */
typedef struct {
    const char *name;
    const char *title;
    double initial_mbar;       /* Druck bei t=0                                */
    double plateau_mbar;       /* Ziel bei laufender Pumpe                     */
    double rate_up;            /* mbar/s Anstieg bei laufender Pumpe           */
    double leak_rate;          /* mbar/s Abfall bei stehender Pumpe (0 = haelt) */
    double leak_floor_mbar;    /* bis hierhin faellt der Leckdruck             */
    double drop_period_s;      /* periodischer Abfall nach jedem Aus           */
    double drop_to_mbar, drop_rate;
    double break_after_s;      /* Rohrbruch: ab t, Abfall auf break_to         */
    double break_to_mbar, break_rate;
    double tap_after_s;        /* Entnahme: Druck wird fuer tap_s auf tap_mbar */
    double tap_mbar, tap_s;    /* gehalten (Pumpe kann nicht dagegen anpumpen) */
    double tap_off_mbar;       /* Niveau bei offenem Hahn OHNE Pumpe           */
    double sensor_fail_after_s;/* ab t: sensor_ok=false                        */
    bool   dead;               /* Pumpe foerdert nicht: Druck bleibt konstant  */
    bool   mode_auto;          /* false = MANUAL + pm_request_on(manual_on_s) */
    uint32_t manual_on_s;      /* Dauer des Timed-On (0 = unbegrenzt)          */
    double duration_s;         /* Simulationsdauer                             */

    /* Erwartung */
    pm_fault_t expect_fault;   /* PM_FAULT_NONE = kein Fault erlaubt           */
    int    expect_min_cycles;  /* mindestens so viele Pumpenstarts             */
    int    expect_max_cycles;  /* hoechstens so viele (-1 = egal)              */
    pm_demand_t expect_demand; /* PM_DEMAND_NONE = nicht geprueft              */
    double expect_fault_before_s; /* Fault muss vor t eintreten (0 = egal)     */
} ps_scenario_t;

typedef struct {
    pm_fault_t fault;          /* erster gelatchter Fault                      */
    double  fault_at_s;        /* Zeitpunkt (-1 = keiner)                      */
    int     cycles;            /* Pumpenstarts (Flanken relay off->on)         */
    double  max_run_s;         /* laengster Lauf                               */
    double  off_at_bar_min;    /* kleinster gefilterter Druck bei AUTO-Aus     */
    double  p_min_bar, p_max_bar;
    bool    demand_seen[8];    /* aufgetretene pm_demand_t-Werte                */
    uint32_t ticks;
} ps_result_t;

/* Firmware-Default-Konfiguration (Fon_*-Defaults aus dp_list.def). */
pm_config_t ps_default_config(void);

/* Szenarienliste (NULL-terminiert ueber name). */
const ps_scenario_t *ps_scenarios(size_t *count);

/* Szenario laufen lassen. */
void ps_run(const ps_scenario_t *sc, ps_result_t *out);

/* Ergebnis gegen die Erwartung pruefen; fuellt bei Verstoss eine kurze
 * Begruendung in why (why_len Bytes). true = erfuellt. */
bool ps_check(const ps_scenario_t *sc, const ps_result_t *r, char *why, size_t why_len);

#ifdef __cplusplus
}
#endif
