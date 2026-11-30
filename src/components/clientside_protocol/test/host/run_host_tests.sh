#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Host test runner for clientside_protocol (fp_auth / fp_session / ...).
#
# WHY this script: the tests need cJSON + mbedTLS. A naive build against the
# system runtime library (libmbedcrypto.so.7) with the Espressif mbedTLS
# HEADERS mixes two ABIs - it compiles and LINKS, but silently produces a
# WRONG hash (the SHA256 context layout differs) and the golden test then
# wrongly reports MISMATCH. This script builds cJSON AND mbedTLS from ONE
# source (the PlatformIO ESP-IDF toolchain) so that headers and code match.
# Alternatively (USE_SYSTEM=1) it builds against the system dev packages.
#
# Usage:   ./run_host_tests.sh
#          SAN=1 ./run_host_tests.sh   (additionally ASan/UBSan - finds leaks,
#                                       buffer overflows and UB in code + tests)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CP="$(cd "$HERE/../.." && pwd)"          # clientside_protocol/
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Work from here so that the relative source/include paths
# (include/, src/...) are right regardless of the caller's CWD.
cd "$CP"

INC=(-Iinclude)
SANFLAGS=()
if [ "${SAN:-0}" = "1" ]; then
    SANFLAGS=(-g -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    echo "== Sanitizer: ASan + UBSan enabled =="
fi
CJSON_SRC=()
MB_OBJS=()
LIBS=()

PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
if [ "${USE_SYSTEM:-0}" = "1" ]; then
    echo "== Mode: system dev packages (libcjson-dev / libmbedtls-dev) =="
    INC+=(-I/usr/include/cjson)
    LIBS=(-lcjson -lmbedcrypto)
else
    # Find cJSON in an installed IDF. Note: since IDF 6 there is no
    # components/json any more - the project is pinned to IDF 5.5.x
    # (platformio.ini: espressif32@6.13.0 -> framework-espidf@3.5xxxx),
    # so search all framework-espidf* directories.
    CJDIR=""
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    MBROOT="$(find "$PIO_PKGS" -type d -path '*mbedtls/repo' 2>/dev/null | head -1 || true)"
    [ -n "$CJDIR" ] || { echo "ERROR: cJSON source not found in any framework-espidf* (IDF 5.5.x installed?)" >&2; exit 1; }
    [ -n "$MBROOT" ]        || { echo "ERROR: mbedTLS source not found in the toolchain." >&2; exit 1; }
    echo "== Mode: toolchain sources =="
    echo "   cJSON  : $CJDIR"
    echo "   mbedTLS: $MBROOT"

    # Minimal config: only HMAC-SHA256 + Base64, WITHOUT PSA crypto.
    CFG="$WORK/mini_mbedtls_config.h"
    cat > "$CFG" <<'EOF'
#ifndef MBEDTLS_MINI_CONFIG_H
#define MBEDTLS_MINI_CONFIG_H
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_ERROR_C
#endif
EOF
    DCFG="-DMBEDTLS_CONFIG_FILE=\"$CFG\""    # stays ONE argv element (no eval)
    # Exactly the translation units for HMAC-SHA256 + Base64.
    for u in md sha256 base64 platform_util constant_time; do
        gcc "${SANFLAGS[@]}" "$DCFG" -I"$MBROOT/include" -c "$MBROOT/library/$u.c" -o "$WORK/$u.o"
        MB_OBJS+=("$WORK/$u.o")
    done
    INC+=(-I"$CJDIR" -I"$MBROOT/include" "$DCFG")
    CJSON_SRC=("$CJDIR/cJSON.c")
fi

FAIL=0

echo; echo "== 1) Golden Auth Vector (AUTH-CONTRACT.md) =="
if gcc -Wall "${SANFLAGS[@]}" "${INC[@]}" "$HERE/test_auth_golden.c" src/fp_auth.c \
       "${CJSON_SRC[@]}" "${MB_OBJS[@]}" "${LIBS[@]}" -o "$WORK/test_auth"; then
    ( cd "$CP" && "$WORK/test_auth" ) || FAIL=1
else
    FAIL=1
fi

echo; echo "== 2) Session path (hello -> ota_check -> ota_none -> command -> replay) =="
if gcc -Wall "${SANFLAGS[@]}" "${INC[@]}" "$HERE/test_session.c" \
       src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
       "${CJSON_SRC[@]}" "${MB_OBJS[@]}" "${LIBS[@]}" -o "$WORK/test_session"; then
    ( cd "$CP" && "$WORK/test_session" ) || FAIL=1
else
    FAIL=1
fi

# Builds and runs one more test. $1 = title, $2 = name of the binary,
# rest = sources and additional compiler/linker switches.
run_test() {
    local title="$1" bin="$2"; shift 2
    echo; echo "== $title =="
    if gcc -Wall "${SANFLAGS[@]}" "${INC[@]}" -I"$HERE" "$@" \
           "${CJSON_SRC[@]}" "${MB_OBJS[@]}" "${LIBS[@]}" -o "$WORK/$bin"; then
        ( cd "$CP" && "$WORK/$bin" ) || FAIL=1
    else
        FAIL=1
    fi
}

AUTH=(src/fp_auth.c)
CORE=(src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c)

run_test "3) Envelope (build, type classification, malformed input)" test_envelope \
    "$HERE/test_envelope.c" src/fp_envelope.c src/fountain_msgs.c
run_test "4) Auth negative paths (canonicalisation, tampering, context, replay)" test_auth_negative \
    "$HERE/test_auth_negative.c" "${AUTH[@]}"
run_test "5) Message layer (meta table, parse/build of all messages, rejects)" test_msgs \
    "$HERE/test_msgs.c" src/fountain_msgs.c
run_test "6) Session state machine (ordering, rejects, replay, OTA, close)" test_session_fsm \
    -DFP_LOG_SILENT "$HERE/test_session_fsm.c" "${CORE[@]}"
# Allocator intercepted via linker wrap: every malloc/calloc/realloc/strdup
# call site of the protocol code (and of cJSON/mbedTLS when built from source)
# fails in turn.
# (SAN=1 only) Known finding in the GENERATED message layer: the builders attach
# containers via cJSON_AddItemToObject(o, key, cJSON_Duplicate(..)); if copying
# the key fails there (OOM), the duplicate is leaked. This has to be fixed in
# the generator (fountain_proto_schema/generate.py), not in the generated
# file - until then it is excluded from the leak check.
printf 'leak:fp_hello_build\nleak:fp_dp_report_build\n' > "$WORK/lsan.supp"
export LSAN_OPTIONS="suppressions=$WORK/lsan.supp:print_suppressions=0"
run_test "7) Out of memory (every allocation fails once: no crash, no forgery)" test_alloc_fail \
    -DFP_LOG_SILENT "$HERE/test_alloc_fail.c" "${CORE[@]}" \
    -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup
unset LSAN_OPTIONS
# fp_ws / fp_task are ESP-IDF code; here they are built against small stand-in
# headers (test/host/mocks: FreeRTOS, esp_websocket_client, esp_log, esp_timer),
# and the tests provide the recording implementations for them.
MOCKS=(-I"$HERE/mocks")

run_test "8) fp_ws (client configuration, events, frame reassembly, sending)" test_ws \
    "${MOCKS[@]}" "$HERE/test_ws.c" src/fp_ws.c
# fp_task.c is pulled into test_task.c via #include (static functions).
run_test "9) fp_task (start/rollback, TX path, alerts, OTA transition, 1-s scheduler)" test_task \
    -DFP_LOG_SILENT "${MOCKS[@]}" "$HERE/test_task.c" \
    src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c

echo
if [ "$FAIL" = "0" ]; then
    echo "== ALL HOST TESTS PASSED =="
else
    echo "== HOST TESTS FAILED ==" >&2
fi
exit $FAIL
