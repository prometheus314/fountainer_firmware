#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Host-Test fuer datapoints.c (dp_write_batch Validierung + Atomaritaet +
# Konkurrenz). datapoints.c ist ESP-IDF-gekoppelt (FreeRTOS-Mutex, NVS,
# esp_log/esp_system) -> wir bauen gegen leichte Mocks (test/host/mocks/) und
# cJSON aus der PlatformIO-Toolchain (wie run_host_tests.sh der
# clientside_protocol-Komponente). Der DP-Mutex-Mock ist eine ECHTE
# pthread-Mutex, damit der Konkurrenz-Stresstest reale Serialisierung prueft.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/test_datapoints"

# cJSON-Quelle finden: bevorzugt System, sonst framework-espidf* (IDF 5.5.x).
CJDIR=""
CJSON_INC=()
CJSON_SRC=()
if [ -f /usr/include/cjson/cJSON.h ]; then
    CJSON_INC=(-I/usr/include/cjson)
    CJSON_LINK=(-lcjson)
else
    PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    [ -n "$CJDIR" ] || { echo "FEHLER: cJSON-Quelle nicht gefunden (IDF 5.5.x installiert?)" >&2; exit 1; }
    echo "   cJSON: $CJDIR"
    CJSON_INC=(-I"$CJDIR")
    CJSON_SRC=("$CJDIR/cJSON.c")
    CJSON_LINK=()
fi

gcc -Wall -Wextra -pthread -O1 \
    -I "$HERE/mocks" \
    -I "$ESP/src/components/datapoints" \
    "${CJSON_INC[@]}" \
    "$HERE/test_datapoints.c" \
    "$ESP/src/components/datapoints/datapoints.c" \
    "$HERE/mocks/mocks.c" \
    "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUT"

"$OUT"
