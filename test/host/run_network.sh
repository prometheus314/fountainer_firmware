#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host tests of the network layer (src/network) — gcc, no ESP-IDF:
#   test_local_rate_limit   token bucket + strike window of the local server
#   test_local_buffer_pool  fixed RX frame pool
#   test_net_utils          IPv4 literal / DNS name resolution
#   test_local_protocol     local Fountain session (local_protocol.c) against the
#                           real fp_session/fp_auth stack: handshake, auth,
#                           replay, malformed and hostile frames
#   test_local_server       local_server.c for 1, 2 and 5 clients: accept, frame
#                           intake, limits, close paths, idle timeout
#   test_task_com           command / dp_write application, log and history
#                           batches, protocol start and its callbacks
#   test_link_quality       sliding windows, POOR/GOOD edges, sample cadence
#   test_ota_task           update flow with every failure branch, real SHA-256
#   test_wlan_com           credentials, addressing, reconnect backoff, teardown
# Mocks: test/host/mocks_network (searched first) on top of test/host/mocks;
# shared stubs: test/host/stubs_common.c. Check macro: src/selftest/tcheck.h.
# cJSON and mbedTLS (HMAC-SHA256/Base64 only) come from the PlatformIO ESP-IDF
# package or, without it, from the system packages (see below).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

NET="$ESP/src/network"
LOC="$NET/local_server"

INC=(-I "$HERE/mocks_network" -I "$HERE/mocks" -I "$HERE" -I "$ESP/src/selftest"
     -I "$NET" -I "$LOC" -I "$ESP/src/core" -I "$ESP/src/device"
     -I "$ESP/src/components/datapoints"
     -I "$ESP/src/components/event_manager/include" -I "$ESP/src/components/logging/include"
     -I "$ESP/src/components/pressure_history/include"
     -I "$ESP/src/components/clientside_protocol/include"
     -I "$ESP/src/components/factory_config/include"
     -I "$ESP/src/components/scripting/include"
     -I "$ESP/src/components/task_manager/include")
CFLAGS=(-Wall -Wextra -Wno-unused-variable -O1 -g -fsanitize=address,undefined -fsanitize=float-cast-overflow -DFW_SELFTEST=1 ${TCHECK_VERBOSE:+-DTCHECK_VERBOSE})
MOCK=("$HERE/mocks_network/mock_net.c")

# cJSON + mbedTLS: from the PlatformIO ESP-IDF package if it is installed (one
# source for headers and code; mixing toolchain headers with a system
# libmbedcrypto silently yields wrong hashes), otherwise the system packages
# libcjson-dev / libmbedtls-dev (headers and library from the same package).
PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
CJDIR=""
for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
    [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
done
MBROOT=""
for d in "$PIO_PKGS"/framework-espidf*/components/mbedtls/mbedtls; do
    [ -f "$d/library/sha256.c" ] && MBROOT="$d" && break
done
[ -n "$MBROOT" ] || MBROOT="$(find "$PIO_PKGS" -type d -path '*mbedtls/repo' 2>/dev/null | head -1 || true)"

if [ -n "$CJDIR" ] && [ -n "$MBROOT" ]; then
    MBDIR="$OUTDIR/net_mbedtls"
    mkdir -p "$MBDIR"
    cat > "$MBDIR/mini_mbedtls_config.h" <<'CFG'
#ifndef MBEDTLS_MINI_CONFIG_H
#define MBEDTLS_MINI_CONFIG_H
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_ERROR_C
#endif
CFG
    MBINC=(-I"$MBROOT/include" "-DMBEDTLS_CONFIG_FILE=\"$MBDIR/mini_mbedtls_config.h\"")
    MB_OBJS=()
    for u in md sha256 base64 platform_util constant_time; do
        gcc "${MBINC[@]}" -c "$MBROOT/library/$u.c" -o "$MBDIR/$u.o"
        MB_OBJS+=("$MBDIR/$u.o")
    done
    INC+=(-I"$CJDIR" "${MBINC[@]}")
    CJSON=("$CJDIR/cJSON.c")
elif [ -f /usr/include/cjson/cJSON.h ] && [ -f /usr/include/mbedtls/md.h ]; then
    INC+=(-I/usr/include/cjson)
    CJSON=(-lcjson)
    MB_OBJS=(-lmbedcrypto)
else
    echo "ERROR: neither the ESP-IDF sources (cJSON, mbedTLS) nor libcjson-dev/libmbedtls-dev found" >&2
    exit 1
fi
FP="$ESP/src/components/clientside_protocol/src"
FP_SESSION=("$FP/fp_session.c" "$FP/fp_envelope.c" "$FP/fp_auth.c" "$FP/fountain_msgs.c")
DP=("$ESP/src/components/datapoints/datapoints.c")

# The protocol component logs through printf on the host ("[I fp_session] ...");
# keep the test output to the check lines.
quiet() { "$@" 2>&1 | { grep -v '^\[[IWE] ' || true; }; }
STUBS=("$HERE/stubs_common.c" "$HERE/mocks/mocks.c")

echo "== test_local_rate_limit"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_local_rate_limit.c" "$LOC/local_rate_limit.c" \
    -o "$OUTDIR/test_local_rate_limit"
"$OUTDIR/test_local_rate_limit"

echo "== test_local_buffer_pool"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_local_buffer_pool.c" "$LOC/local_buffer_pool.c" \
    "${MOCK[@]}" -o "$OUTDIR/test_local_buffer_pool"
"$OUTDIR/test_local_buffer_pool"

echo "== test_net_utils"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_net_utils.c" "$NET/net_utils.c" \
    "${MOCK[@]}" "${STUBS[@]}" -o "$OUTDIR/test_net_utils"
"$OUTDIR/test_net_utils"

echo "== test_local_protocol"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_local_protocol.c" "$LOC/local_protocol.c" \
    "${FP_SESSION[@]}" "${DP[@]}" "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" "${MB_OBJS[@]}" \
    -lm -o "$OUTDIR/test_local_protocol"
quiet "$OUTDIR/test_local_protocol"

# local_server.c for the shipped slot count (1) and for 2 and 5 slots; 5 also
# reaches the descriptor-queue overflow paths.
for n in 1 2 5; do
    echo "== test_local_server (LOCAL_SERVER_MAX_CLIENTS=$n)"
    gcc "${CFLAGS[@]}" -DLOCAL_SERVER_MAX_CLIENTS=$n "${INC[@]}" "$HERE/test_local_server.c" \
        "$LOC/local_server.c" "$LOC/local_buffer_pool.c" "$LOC/local_rate_limit.c" \
        "${FP_SESSION[@]}" "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" "${MB_OBJS[@]}" \
        -lm -o "$OUTDIR/test_local_server_$n"
    quiet "$OUTDIR/test_local_server_$n"
done

echo "== test_task_com"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_task_com.c" "$NET/task_com.c" \
    "${DP[@]}" "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" -lm -o "$OUTDIR/test_task_com"
"$OUTDIR/test_task_com"

echo "== test_link_quality"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_link_quality.c" "$NET/link_quality.c" "$NET/link_score.c" \
    "${DP[@]}" "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" -lm -o "$OUTDIR/test_link_quality"
"$OUTDIR/test_link_quality"

echo "== test_ota_task"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_ota_task.c" "$NET/ota_task.c" \
    "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" "${MB_OBJS[@]}" -lm -o "$OUTDIR/test_ota_task"
"$OUTDIR/test_ota_task"

echo "== test_wlan_com"
gcc "${CFLAGS[@]}" "${INC[@]}" "$HERE/test_wlan_com.c" "$NET/wlan_com.c" "$NET/net_utils.c" \
    "${DP[@]}" "${MOCK[@]}" "${STUBS[@]}" "${CJSON[@]}" -lm -o "$OUTDIR/test_wlan_com"
"$OUTDIR/test_wlan_com"
