#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host module tests — gcc, without ESP-IDF:
#   test_pump_scenarios  pressure scenarios (src/selftest/pump_scenarios.c)
#                        against pump_manager.c with the firmware defaults;
#                        the same scenarios run in the on-target selftest.
#   test_command         command.c: protocol mapping + execution (stubs).
#   test_network_config  network_config.c against real datapoints + cJSON,
#                        NVS/time/event/reboot mocks, trial state machine.
#   test_pump_task       pump_task.c + pump_manager.c + datapoints.c with a
#                        controllable HAL: override, jump filter, debounce,
#                        command/ack datapoints, relay failure, alerts.
# All stubs live in test/host/stubs_common.c (+ stubs_pump.c), the mocks
# in test/host/mocks/. Check macro: src/selftest/tcheck.h.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

# cJSON as in run_datapoints.sh
CJSON_INC=(); CJSON_SRC=(); CJSON_LINK=()
if [ -f /usr/include/cjson/cJSON.h ]; then
    CJSON_INC=(-I/usr/include/cjson); CJSON_LINK=(-lcjson)
else
    PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
    CJDIR=""
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    [ -n "$CJDIR" ] || { echo "ERROR: cJSON source not found (IDF 5.5.x installed?)" >&2; exit 1; }
    CJSON_INC=(-I"$CJDIR"); CJSON_SRC=("$CJDIR/cJSON.c")
fi

INC=(-I "$HERE/mocks" -I "$HERE" -I "$ESP/src/selftest" -I "$ESP/src/device" -I "$ESP/src/core"
     -I "$ESP/src/network" -I "$ESP/src/components/datapoints"
     -I "$ESP/src/components/event_manager/include" -I "$ESP/src/components/logging/include"
     -I "$ESP/src/components/pressure_history/include" -I "$ESP/src/components/clientside_protocol/include"
     -I "$ESP/src/components/task_manager/include" "${CJSON_INC[@]}")
CFLAGS=(-Wall -Wextra -Wno-unused-variable -O1 -pthread -DFW_SELFTEST=1 ${TCHECK_VERBOSE:+-DTCHECK_VERBOSE})

echo "== test_pump_scenarios"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_pump_scenarios.c" "$ESP/src/selftest/pump_scenarios.c" \
    "$ESP/src/device/pump_manager.c" -lm -o "$OUTDIR/test_pump_scenarios"
"$OUTDIR/test_pump_scenarios"

echo "== test_command"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_command.c" "$HERE/stubs_common.c" "$HERE/mocks/mocks.c" "$HERE/stubs_pump.c" \
    "$ESP/src/device/command.c" -o "$OUTDIR/test_command"
"$OUTDIR/test_command"

echo "== test_network_config"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_network_config.c" "$HERE/stubs_common.c" "$HERE/mocks/mocks.c" \
    "$ESP/src/network/network_config.c" "$ESP/src/components/datapoints/datapoints.c" \
    "${CJSON_SRC[@]}" -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_network_config"
"$OUTDIR/test_network_config"

echo "== test_pump_task"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_pump_task.c" "$HERE/stubs_common.c" "$HERE/mocks/mocks.c" \
    "$ESP/src/device/pump_task.c" "$ESP/src/device/pump_manager.c" \
    "$ESP/src/components/datapoints/datapoints.c" \
    "${CJSON_SRC[@]}" -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_pump_task"
"$OUTDIR/test_pump_task"
