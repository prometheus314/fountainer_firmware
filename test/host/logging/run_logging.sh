#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Host-Tests Logging-Erweiterungen — gcc, ohne ESP-IDF.
#   test_log_repeat   Wiederholungs-Unterdrueckung (src/components/logging/src/log_repeat.c, pur)
# Der Byte-Ring selbst wird weiter in test/host/run.sh (test_log_ring) geprueft.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ESP="$(cd "$HERE/../../.." && pwd)"
OUTDIR="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/fw_host"
mkdir -p "$OUTDIR"

echo "   test_log_repeat"
gcc -Wall -Wextra -O1 \
    -I "$ESP/src/components/logging/include" -I "$ESP/src/selftest" \
    "$HERE/test_log_repeat.c" "$ESP/src/components/logging/src/log_repeat.c" \
    -o "$OUTDIR/test_log_repeat"
"$OUTDIR/test_log_repeat"
