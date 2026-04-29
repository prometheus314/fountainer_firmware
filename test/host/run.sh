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

# Datapoints (dp_write_batch: Validierung, Atomaritaet, Konkurrenz). Braucht
# cJSON aus der Toolchain + Mocks -> eigener Runner.
bash "$HERE/run_datapoints.sh"