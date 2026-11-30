#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host tests of the scripting component (src/components/scripting) - gcc, no
# ESP-IDF. Separate section with its own NVS mock (mocks/nvs.h: in-memory
# store with fault injection); the other mocks come from test/host/mocks.
#   test_script_store    NVS blob tier: CRC, round trip, reboot, erase, faults
#   test_scripting_core  commands/states + Script_* mirror (datapoints.c),
#                        engine control through mocks/script_runner_mock.c
#   test_script_engine   real Duktape engine (vendored duktape.c) + JS API on
#                        the budgeted arena mock (mocks/multi_heap.h)
#   test_script_chunks   Base64 + chunk assembler (script_put/script_get), pure
#   test_script_proto    script_put/script_get as cJSON commands through
#                        scripting.c (staging -> Script_Command 1 -> store)
#   test_script_examples every examples/scripts/*.js in the real engine:
#                        load + 1500 ticks on a pressure/relay profile
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

CJSON_INC=(); CJSON_SRC=(); CJSON_LINK=()
if [ -f /usr/include/cjson/cJSON.h ]; then
    CJSON_INC=(-I/usr/include/cjson); CJSON_LINK=(-lcjson)
else
    PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
    CJDIR=""
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    [ -n "$CJDIR" ] || { echo "ERROR: cJSON source not found" >&2; exit 1; }
    CJSON_INC=(-I"$CJDIR"); CJSON_SRC=("$CJDIR/cJSON.c")
fi

COMMON=(-Wall -Wextra -pthread -O1
        -I "$HERE/mocks" -I "$ESP/test/host/mocks"
        -I "$ESP/src/components/scripting/include"
        -I "$ESP/src/components/scripting/duktape"
        -I "$ESP/src/components/datapoints"
        -I "$ESP/src/components/logging/include"
        -I "$ESP/src/selftest")

echo "   test_script_store"
gcc "${COMMON[@]}" \
    "$HERE/test_script_store.c" \
    "$ESP/src/components/scripting/src/script_store.c" \
    "$HERE/mocks/mocks_scripting.c" \
    -o "$OUTDIR/test_script_store"
"$OUTDIR/test_script_store"

echo "   test_script_chunks"
gcc "${COMMON[@]}" \
    "$HERE/test_script_chunks.c" \
    "$ESP/src/components/scripting/src/script_chunks.c" \
    "$ESP/src/components/scripting/src/script_store.c" \
    "$HERE/mocks/mocks_scripting.c" \
    -o "$OUTDIR/test_script_chunks"
"$OUTDIR/test_script_chunks"

# Source lists: store/chunks/proto core (no engine) and engine (Duktape).
CORE_SRCS=(
    "$ESP/src/components/scripting/src/scripting.c"
    "$ESP/src/components/scripting/src/script_store.c"
    "$ESP/src/components/scripting/src/script_chunks.c"
    "$ESP/src/components/scripting/src/script_proto.c"
    "$ESP/src/components/datapoints/datapoints.c"
    "$HERE/mocks/mocks_scripting.c"
    "$HERE/mocks/script_runner_mock.c"
)
ENGINE_SRCS=(
    "$ESP/src/components/scripting/src/script_engine.c"
    "$ESP/src/components/scripting/src/js_binding.c"
    "$ESP/src/components/scripting/src/script_arena.c"
    "$ESP/src/components/datapoints/datapoints.c"
    "$HERE/mocks/mocks_scripting.c"
)

echo "   test_scripting_core"
gcc "${COMMON[@]}" "${CJSON_INC[@]}" \
    "$HERE/test_scripting_core.c" \
    "${CORE_SRCS[@]}" \
    "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_scripting_core"
"$OUTDIR/test_scripting_core"

echo "   test_script_proto"
gcc "${COMMON[@]}" "${CJSON_INC[@]}" \
    "$HERE/test_script_proto.c" \
    "${CORE_SRCS[@]}" \
    "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_script_proto"
"$OUTDIR/test_script_proto"

echo "   test_script_engine"
# The Duktape amalgamation (4 MB of source) is recompiled only when it changes.
DUK_SRC="$ESP/src/components/scripting/duktape/duktape.c"
DUK_OBJ="$OUTDIR/duktape_host.o"
if [ ! -f "$DUK_OBJ" ] || [ "$DUK_SRC" -nt "$DUK_OBJ" ] || [ "$ESP/src/components/scripting/duktape/duk_config.h" -nt "$DUK_OBJ" ]; then
    gcc -std=gnu99 -O1 -w -I "$ESP/src/components/scripting/duktape" -c "$DUK_SRC" -o "$DUK_OBJ"
fi
gcc "${COMMON[@]}" "${CJSON_INC[@]}" \
    "$HERE/test_script_engine.c" \
    "${ENGINE_SRCS[@]}" \
    "$DUK_OBJ" \
    "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_script_engine"
"$OUTDIR/test_script_engine"

echo "   test_script_examples (examples/scripts/*.js)"
# Example log() calls do not go to the console (only counted).
gcc "${COMMON[@]}" "${CJSON_INC[@]}" -DSCRIPTING_LOG_TO_CONSOLE=0 \
    "$HERE/test_script_examples.c" \
    "${ENGINE_SRCS[@]}" \
    "$DUK_OBJ" \
    "${CJSON_SRC[@]}" \
    -lm "${CJSON_LINK[@]}" -o "$OUTDIR/test_script_examples"
"$OUTDIR/test_script_examples" "$ESP"/examples/scripts/*.js
