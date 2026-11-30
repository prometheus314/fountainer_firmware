#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Duktape vendoring (docs/Scripting.md §7): generates, from the original tarball
# duktape-2.7.0.tar.xz (https://duktape.org/, MIT), the amalgamated sources
# src/components/scripting/duktape/{duktape.c,duktape.h,duk_config.h} with the
# Fountainer profile:
#   - config/examples/low_memory.yaml  (no tracebacks, no ES6+, no
#     Buffer/JX/JC, small string table, lightfunc builtins; VERBOSE_ERRORS
#     back on, plus AUGMENT_ERROR_CREATE + PC2LINE + FUNC_FILENAME: error texts
#     with line number for the textarea; costs a few bytes per function)
#   - config/examples/rom_builtins.yaml (builtins in flash, writable global
#     object via ROM_GLOBAL_INHERIT -> little RAM per heap)
#   - interrupt counter + exec timeout hook and fatal handler from
#     script_engine.c (fixup lines at the end of duk_config.h)
#   - reduced C recursion limits (task stack 12 kB: 60 nesting levels)
#   - disabled (no script/no API needs them): RegExp (literals and RegExp
#     arguments of replace/split/match), the Duktape object (fin/gc/act),
#     Section B (escape/substr) and the default allocators (script_engine.c
#     brings its own). JSON stays (logging of objects); finalizers stay:
#     without DUK_USE_FINALIZER_SUPPORT 2.7.0 does not build (duk_push_heapptr).
# Re-run only for a Duktape update; the result is checked in.
# Prerequisite: docker (Python 2 container, see below).
#
#   tools/vendor_duktape.sh <path/to/duktape-2.7.0.tar.xz>
set -euo pipefail
TARBALL="${1:?specify the tarball duktape-2.7.0.tar.xz}"
EXPECT_SHA="90f8d2fa8b5567c6899830ddef2c03f3c27960b11aca222fa17aa7ac613c2890"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
DST="$HERE/src/components/scripting/duktape"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "$EXPECT_SHA  $TARBALL" | sha256sum -c - >/dev/null || { echo "ERROR: SHA-256 of the tarball does not match"; exit 1; }
tar -xJf "$TARBALL" -C "$WORK"
SRC="$WORK/duktape-2.7.0"

# The Duktape 2.7.0 tools are Python 2 scripts (bytes/str mix); locally
# there is only Python 3 -> run in the container python:2.7-slim (+PyYAML).
# Only the original tarball is used (SHA-256 checked above).
docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$WORK:/w" -w /w python:2.7-slim sh -c '
    pip install --quiet --user "pyyaml==5.4.1" >/dev/null 2>&1 &&
    python /w/duktape-2.7.0/tools/configure.py \
        --output-directory /w/out \
        --option-file /w/duktape-2.7.0/config/examples/low_memory.yaml \
        --option-file /w/duktape-2.7.0/config/examples/rom_builtins.yaml \
        --rom-support --rom-auto-lightfunc \
        -DDUK_USE_INTERRUPT_COUNTER \
        -DDUK_USE_VERBOSE_ERRORS \
        -DDUK_USE_AUGMENT_ERROR_CREATE \
        -DDUK_USE_PC2LINE \
        -DDUK_USE_FUNC_FILENAME_PROPERTY \
        -DDUK_USE_NATIVE_CALL_RECLIMIT=60 \
        -DDUK_USE_COMPILER_RECLIMIT=60 \
        -DDUK_USE_MARK_AND_SWEEP_RECLIMIT=64 \
        -DDUK_USE_JSON_DEC_RECLIMIT=50 \
        -DDUK_USE_JSON_ENC_RECLIMIT=50 \
        -UDUK_USE_DATE_BUILTIN \
        -UDUK_USE_REGEXP_SUPPORT \
        -UDUK_USE_ES6_REGEXP_SYNTAX \
        -UDUK_USE_DUKTAPE_BUILTIN \
        -UDUK_USE_SECTION_B \
        -UDUK_USE_PROVIDE_DEFAULT_ALLOC_FUNCTIONS \
        --fixup-line "/* --- Fountainer (tools/vendor_duktape.sh): Hooks aus script_engine.c --- */" \
        --fixup-line "#undef DUK_USE_EXEC_TIMEOUT_CHECK" \
        --fixup-line "extern int script_engine_timeout_check(void *udata);" \
        --fixup-line "#define DUK_USE_EXEC_TIMEOUT_CHECK(udata) script_engine_timeout_check(udata)" \
        --fixup-line "#undef DUK_USE_FATAL_HANDLER" \
        --fixup-line "extern void script_engine_fatal(void *udata, const char *msg);" \
        --fixup-line "#define DUK_USE_FATAL_HANDLER(udata,msg) script_engine_fatal((udata),(msg))" \
        --quiet'

mkdir -p "$DST"
cp "$WORK/out/duktape.c" "$WORK/out/duktape.h" "$WORK/out/duk_config.h" "$DST/"
cp "$SRC/LICENSE.txt" "$DST/LICENSE.txt"
cp "$SRC/AUTHORS.rst" "$DST/AUTHORS.rst"
ls -la "$DST"
