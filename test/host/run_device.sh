#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host tests of the device, core and main layers — gcc, without ESP-IDF:
#   test_pump_manager_edge  pump_manager.c: timed-on ceiling, start history,
#                           request rules, event bookkeeping, filters.
#   test_command_edge       command.c: duration saturation, argument limits.
#   test_data_store         data_store.c: float/string store, bounds.
#   test_debug              debug.c: level filter, console output.
#   test_system             system.c: deferred reboot sequence.
#   test_power_mgmt         power_mgmt.c: low/high transitions, lock balance.
#   test_task_measure       task_measure.c: climate/pressure-noise cycle.
#   test_onewire_am2302     onewire_am2302.c against a simulated sensor.
#   test_status_led         status_led.c: boot display, session, relay blink.
#   test_hal                hal.c against simulated ADS1115/LEDC/GPIO drivers
#                           (run once per hardware revision).
#   test_tables             task_table.c + watchdog_table.c.
#   test_canopen_task       canopen_task.c + co_core.c behind a TWAI mock.
# Extra mocks live in test/host/mocks_device/ (searched before mocks/).
# Check macro: src/selftest/tcheck.h. Set TCHECK_VERBOSE=1 to list all checks.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

# cJSON as in run_modules.sh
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

# Include path of the existing module tests (shared stubs and mocks only).
INC_BASE=(-I "$HERE/mocks" -I "$HERE" -I "$ESP/src/selftest" -I "$ESP/src/device" -I "$ESP/src/core"
          -I "$ESP/src/network" -I "$ESP/src/components/datapoints"
          -I "$ESP/src/components/event_manager/include" -I "$ESP/src/components/logging/include"
          -I "$ESP/src/components/pressure_history/include"
          -I "$ESP/src/components/clientside_protocol/include"
          -I "$ESP/src/components/task_manager/include" "${CJSON_INC[@]}")
# Tests with simulated drivers: the device mocks shadow the shared ones.
INC=(-I "$HERE/mocks_device" "${INC_BASE[@]}" -I "$ESP/src/main"
     -I "$ESP/src/components/factory_config/include" -I "$ESP/src/components/watchdog/include"
     -I "$ESP/src/components/canopen/include")
CFLAGS=(-Wall -Wextra -Wno-unused-variable -O1 -pthread -DFW_SELFTEST=1 -D_GNU_SOURCE
        ${TCHECK_VERBOSE:+-DTCHECK_VERBOSE})
DP="$ESP/src/components/datapoints/datapoints.c"

echo "== test_pump_manager_edge"
gcc "${CFLAGS[@]}" "${INC_BASE[@]}" "$HERE/test_pump_manager_edge.c" "$ESP/src/device/pump_manager.c" \
    -lm -o "$OUTDIR/test_pump_manager_edge"
"$OUTDIR/test_pump_manager_edge"

echo "== test_command_edge"
gcc "${CFLAGS[@]}" "${INC_BASE[@]}" "$HERE/test_command_edge.c" "$HERE/stubs_common.c" "$HERE/mocks/mocks.c" \
    "$HERE/stubs_pump.c" "$ESP/src/device/command.c" -o "$OUTDIR/test_command_edge"
"$OUTDIR/test_command_edge"

echo "== test_data_store"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_data_store.c" "$ESP/src/core/data_store.c" \
    -lm -o "$OUTDIR/test_data_store"
"$OUTDIR/test_data_store"

echo "== test_debug"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_debug.c" "$ESP/src/core/debug.c" -o "$OUTDIR/test_debug"
"$OUTDIR/test_debug"

echo "== test_system"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_system.c" "$ESP/src/core/system.c" -o "$OUTDIR/test_system"
"$OUTDIR/test_system"

echo "== test_power_mgmt"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_power_mgmt.c" "$ESP/src/core/power_mgmt.c" "$DP" \
    "$HERE/mocks/mocks.c" "${CJSON_SRC[@]}" -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_power_mgmt"
"$OUTDIR/test_power_mgmt"

echo "== test_task_measure"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_task_measure.c" "$ESP/src/device/task_measure.c" \
    "$ESP/src/core/data_store.c" "$DP" "$HERE/mocks/mocks.c" "${CJSON_SRC[@]}" -lm "${CJSON_LINK[@]}" \
    -o "$OUTDIR/test_task_measure"
"$OUTDIR/test_task_measure"

echo "== test_onewire_am2302"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_onewire_am2302.c" "$ESP/src/device/onewire_am2302.c" \
    -o "$OUTDIR/test_onewire_am2302"
"$OUTDIR/test_onewire_am2302"

echo "== test_status_led"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_status_led.c" "$ESP/src/device/status_led.c" \
    -o "$OUTDIR/test_status_led"
"$OUTDIR/test_status_led"

echo "== test_hal"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_hal.c" "$ESP/src/device/hal.c" -lm -o "$OUTDIR/test_hal"
"$OUTDIR/test_hal"
"$OUTDIR/test_hal" hw2

echo "== test_tables"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_tables.c" "$ESP/src/main/task_table.c" \
    "$ESP/src/main/watchdog_table.c" -o "$OUTDIR/test_tables"
"$OUTDIR/test_tables"

echo "== test_canopen_task"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_canopen_task.c" "$ESP/src/device/canopen_task.c" \
    "$ESP/src/components/canopen/src/co_core.c" "$DP" "$HERE/mocks/mocks.c" "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_canopen_task"
"$OUTDIR/test_canopen_task"

echo "== device tests: all passed"
