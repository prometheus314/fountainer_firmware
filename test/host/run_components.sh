#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host tests for the framework components (src/components) — gcc, no ESP-IDF.
# Each test links the REAL component source against the deterministic mocks
# in test/host/mocks_components (FreeRTOS without a scheduler, controllable
# clock, in-memory NVS, RAM flash partition):
#
#   test_event_manager     subscribe / publish / unsubscribe, queue limit, re-entrancy
#   test_task_manager      lifecycle, cycle supervision (overrun, stack low), TWDT
#   test_app_watchdog      deadlines, staged recovery, reboot gate, brake, boot diagnosis
#   test_logging_core      gates, record round trip, cursor reads, overflow, repeat summaries
#   test_logging_bridge    system events -> records, ESP-IDF log line capture
#   test_logging_flash     slot choice, persist gate, previous-boot read / ack, flash errors
#   test_pressure_history  timestamps, statistics, cursor reads, sequence-range corners
#   test_factory_config    factory partition parsing, fallback identity, certificate pair
#   test_datapoints_nvs    per-key persistence, load fallbacks, legacy blob, reports, catalog
#   test_co_core_edges     CANopen protocol errors, limits and timing corners
#
# Include order matters: mocks_components comes first and shadows the headers
# of the same name in test/host/mocks; that directory still supplies the
# rest (esp_system.h, esp_heap_caps.h, ...). Check macro: src/selftest/tcheck.h
# (set TCHECK_VERBOSE=1 to list every check).
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

# cJSON as in run_datapoints.sh: system package, else the ESP-IDF copy.
CJSON_INC=(); CJSON_SRC=(); CJSON_LINK=()
if [ -f /usr/include/cjson/cJSON.h ]; then
    CJSON_INC=(-I/usr/include/cjson); CJSON_LINK=(-lcjson)
else
    PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
    CJDIR=""
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    [ -n "$CJDIR" ] || { echo "ERROR: cJSON source not found (ESP-IDF 5.5.x installed?)" >&2; exit 1; }
    CJSON_INC=(-I"$CJDIR"); CJSON_SRC=("$CJDIR/cJSON.c")
fi

C="$ESP/src/components"
M="$HERE/mocks_components"
INC=(-I "$M" -I "$HERE/mocks" -I "$ESP/src/selftest"
     -I "$C/event_manager/include" -I "$C/task_manager/include" -I "$C/watchdog/include"
     -I "$C/logging/include" -I "$C/pressure_history/include" -I "$C/factory_config/include"
     -I "$C/datapoints" -I "$C/canopen/include")
CFLAGS=(-Wall -Wextra -O1 ${TCHECK_VERBOSE:+-DTCHECK_VERBOSE})
MOCKS=("$M/mocks_components.c")
LOGGING=("$C/logging/src/logging_core.c" "$C/logging/src/log_ring.c" "$C/logging/src/log_repeat.c"
         "$C/logging/src/logging_flash.c")

# build_run <name> <sources...>: compile test/host/<name>.c with the sources and run it.
build_run() {
    local name="$1"; shift
    echo "== $name"
    gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/$name.c" "$@" -lm -o "$OUTDIR/$name"
    "$OUTDIR/$name"
}

build_run test_event_manager    "$C/event_manager/src/event_manager.c" "${MOCKS[@]}"
build_run test_task_manager     "$C/task_manager/src/task_manager.c" "$M/stub_event_log.c" "${MOCKS[@]}"
build_run test_app_watchdog     "$C/watchdog/src/app_watchdog.c" "$M/stub_event_log.c" "${MOCKS[@]}"
build_run test_logging_core     "${LOGGING[@]}" "${MOCKS[@]}"
build_run test_logging_bridge   "${LOGGING[@]}" "$C/logging/src/logging_bridge.c" \
                                "$C/event_manager/src/event_manager.c" "${MOCKS[@]}"
build_run test_logging_flash    "${LOGGING[@]}" "${MOCKS[@]}"
build_run test_pressure_history "$C/pressure_history/src/pressure_history.c" \
                                "$C/pressure_history/src/pressure_ring.c" "${MOCKS[@]}"
build_run test_factory_config   "$C/factory_config/factory_config.c" "${MOCKS[@]}"
build_run test_datapoints_nvs   "$C/datapoints/datapoints.c" "${MOCKS[@]}" "$HERE/mocks/mocks.c" \
                                "${CJSON_INC[@]}" "${CJSON_SRC[@]}" "${CJSON_LINK[@]}"
build_run test_co_core_edges    "$C/canopen/src/co_core.c"

echo "== component tests passed"
