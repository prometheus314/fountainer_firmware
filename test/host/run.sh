#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Host-Test der Pumpen-Zustandsmaschine (src/device/pump_manager.c) — ohne
# ESP-IDF, nur gcc. pump_manager ist PURE (kein I/O, kein FreeRTOS): Druck/
# Sensorstatus/Zeit gehen als Parameter hinein, Relais/Zustand/Metriken kommen
# heraus — daher sind KEINE Mocks noetig. Verifiziert die Alt-Garantien
# (Mindestzeiten, Trockenlauf, kein Start ueber OFF, AUTO-Hysterese, Max-
# Laufzeit) plus das neue Verhalten (Drop-Bestaetigung, Recovering/Lockout,
# Demand-Klassifikation, Leck-Verdacht, Startzahl-Schutz, Fault-Ack).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/test_pump_manager"

gcc -Wall -Wextra \
    -I "$ESP/src/device" \
    "$HERE/test_pump_manager.c" "$ESP/src/device/pump_manager.c" \
    -lm -o "$OUT"

"$OUT"

# Link-Score (Link_Robustness_v1): ebenfalls PURE — RSSI/Zaehler rein,
# Score/Hysterese raus; testet Basiskurve, Malus-Caps, EMA und POOR/GOOD.
OUT2="${TMPDIR:-/tmp}/test_link_score"
gcc -Wall -Wextra \
    -I "$ESP/src/network" \
    "$HERE/test_link_score.c" "$ESP/src/network/link_score.c" \
    -o "$OUT2"

"$OUT2"

# Log-Byte-Ring (logger_datenstruktuer.md): ebenfalls PURE — variable Records,
# Wrap-Marker, DROP_OLDEST-Eviction, iter_seek; 100k-Stress gegen Schattenmodell.
OUT3="${TMPDIR:-/tmp}/test_log_ring"
gcc -Wall -Wextra \
    -I "$ESP/src/components/logging/include" \
    "$HERE/test_log_ring.c" "$ESP/src/components/logging/src/log_ring.c" \
    -o "$OUT3"

"$OUT3"

# Druck-Sample-Ring (drucksensor_datenstruktur.md): PURE — DROP_OLDEST,
# lueckenlose Seqs, nicht-destruktiver since_seq-Cursor.
OUT4="${TMPDIR:-/tmp}/test_pressure_ring"
gcc -Wall -Wextra \
    -I "$ESP/src/components/pressure_history/include" \
    "$HERE/test_pressure_ring.c" "$ESP/src/components/pressure_history/src/pressure_ring.c" \
    -o "$OUT4"

"$OUT4"

# CANopen-Slave-Kern (co_core, CiA-301-Teilmenge): PURE — Frames/Zeit rein,
# Frames raus; prueft NMT/Heartbeat, SDO expedited+segmentiert (Toggle,
# Aborts, Timeout), TPDO/RPDO-Mapping via SDO, SYNC, EMCY byteexakt.
OUT5="${TMPDIR:-/tmp}/test_co_core"
gcc -Wall -Wextra \
    -I "$ESP/src/components/canopen/include" \
    "$HERE/test_co_core.c" "$ESP/src/components/canopen/src/co_core.c" \
    -o "$OUT5"

"$OUT5"

# Datapoints (dp_write_batch: Validierung, Atomaritaet, Konkurrenz). Braucht
# cJSON aus der Toolchain + Mocks -> eigener Runner.
bash "$HERE/run_datapoints.sh"

# Modultests: Druckszenarien, command,
# network_config, pump_task — gegen Stubs/Mocks, eigener Runner.
bash "$HERE/run_modules.sh"

# Geraeteschicht (HAL, Sensoren, LED, CANopen-Task, Tabellen), Netzwerk
# (lokaler Server, OTA, WLAN, Link-Qualitaet) und Komponenten (Events, Tasks,
# Watchdog, Logging, Factory-Daten, Datenpunkt-NVS) — je eigener Runner.
bash "$HERE/run_device.sh"
bash "$HERE/run_network.sh"
bash "$HERE/run_components.sh"
