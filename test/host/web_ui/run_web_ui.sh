#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host tests of the web_ui component (src/components/web_ui) - gcc, no ESP-IDF.
#   test_web_auth   Base64, Basic auth check, lockout state machine (web_auth.c is pure)
# The httpd part (web_server.c) is tested on the target via self-test/curl.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

echo "   test_web_auth"
gcc -Wall -Wextra -O1 \
    -I "$ESP/src/components/web_ui/include" -I "$ESP/src/selftest" \
    -I "$ESP/src/components/scripting/include" \
    "$HERE/test_web_auth.c" "$ESP/src/components/web_ui/src/web_auth.c" \
    "$ESP/src/components/scripting/src/script_chunks.c" \
    "$ESP/src/components/scripting/src/script_store.c" \
    "$HERE/../scripting/mocks/mocks_scripting.c" -I "$HERE/../scripting/mocks" \
    -I "$ESP/test/host/mocks" -I "$ESP/src/components/logging/include" -I "$ESP/src/components/datapoints" \
    -o "$OUTDIR/test_web_auth"
"$OUTDIR/test_web_auth"
