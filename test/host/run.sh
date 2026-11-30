#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Host test of the pump state machine (src/device/pump_manager.c) — without
# ESP-IDF, gcc only. pump_manager is PURE (no I/O, no FreeRTOS): pressure/
# sensor status/time go in as parameters, relay/state/metrics come out — so
# NO mocks are needed. Verifies the legacy guarantees (minimum times, dry
# run, no start above OFF, AUTO hysteresis, max runtime) plus the newer
# behaviour (drop confirmation, recovering/lockout, demand classification,
# leak suspicion, starts-per-hour guard, fault ack).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/test_pump_manager"

gcc -Wall -Wextra \
    -I "$ESP/src/device" \
    "$HERE/test_pump_manager.c" "$ESP/src/device/pump_manager.c" \
    -lm -o "$OUT"

"$OUT"

# Link score (Link_Robustness_v1): also PURE — RSSI/counters in,
# score/hysteresis out; tests base curve, penalty caps, EMA and POOR/GOOD.
OUT2="${TMPDIR:-/tmp}/test_link_score"
gcc -Wall -Wextra \
    -I "$ESP/src/network" \
    "$HERE/test_link_score.c" "$ESP/src/network/link_score.c" \
    -o "$OUT2"

"$OUT2"

# Log byte ring (logger_data_structure.md): also PURE — variable records,
# wrap marker, DROP_OLDEST eviction, iter_seek; 100k stress against a shadow model.
OUT3="${TMPDIR:-/tmp}/test_log_ring"
gcc -Wall -Wextra \
    -I "$ESP/src/components/logging/include" \
    "$HERE/test_log_ring.c" "$ESP/src/components/logging/src/log_ring.c" \
    -o "$OUT3"

"$OUT3"

# Pressure sample ring (pressure_sensor_data_structure.md): PURE — DROP_OLDEST,
# gapless seqs, non-destructive since_seq cursor.
OUT4="${TMPDIR:-/tmp}/test_pressure_ring"
gcc -Wall -Wextra \
    -I "$ESP/src/components/pressure_history/include" \
    "$HERE/test_pressure_ring.c" "$ESP/src/components/pressure_history/src/pressure_ring.c" \
    -o "$OUT4"

"$OUT4"

# CANopen slave core (co_core, CiA 301 subset): PURE — frames/time in,
# frames out; checks NMT/heartbeat, SDO expedited+segmented (toggle,
# aborts, timeout), TPDO/RPDO mapping via SDO, SYNC, EMCY byte-exact.
OUT5="${TMPDIR:-/tmp}/test_co_core"
gcc -Wall -Wextra \
    -I "$ESP/src/components/canopen/include" \
    "$HERE/test_co_core.c" "$ESP/src/components/canopen/src/co_core.c" \
    -o "$OUT5"

"$OUT5"

# Datapoints (dp_write_batch: validation, atomicity, concurrency). Needs
# cJSON from the toolchain + mocks -> separate runner.
bash "$HERE/run_datapoints.sh"

# Module tests: pressure scenarios, command,
# network_config, pump_task — against stubs/mocks, separate runner.
bash "$HERE/run_modules.sh"

# Device layer (HAL, sensors, LED, CANopen task, tables), network
# (local server, OTA, WLAN, link quality) and components (events, tasks,
# watchdog, logging, factory data, datapoint NVS) — one runner each.
bash "$HERE/run_device.sh"
bash "$HERE/run_network.sh"
bash "$HERE/run_components.sh"
