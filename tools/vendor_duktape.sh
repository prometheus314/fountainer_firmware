#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Duktape-Vendoring (DOKU/Scripting.md §7): erzeugt aus dem Original-Tarball
# duktape-2.7.0.tar.xz (https://duktape.org/, MIT) die amalgamierten Quellen
# src/components/scripting/duktape/{duktape.c,duktape.h,duk_config.h} mit dem
# Fountainer-Profil:
#   - config/examples/low_memory.yaml  (keine Tracebacks, kein ES6+, kein
#     Buffer/JX/JC, kleine Stringtabelle, Lightfunc-Builtins; VERBOSE_ERRORS
#     wieder an, dazu AUGMENT_ERROR_CREATE + PC2LINE + FUNC_FILENAME: Fehlertexte mit
#     Zeilennummer fuer die Textarea; kostet wenige Bytes je Funktion)
#   - config/examples/rom_builtins.yaml (Builtins im Flash, beschreibbares
#     globales Objekt per ROM_GLOBAL_INHERIT -> wenig RAM je Heap)
#   - Interrupt-Zaehler + Exec-Timeout-Hook und Fatal-Handler aus
#     script_engine.c (Fixup-Zeilen am Ende von duk_config.h)
#   - reduzierte C-Rekursionslimits (Task-Stack 12 kB: 60 Ebenen Verschachtelung)
#   - abgeschaltet (10.11.2026, kein Script/keine API braucht sie): RegExp
#     (Literale und RegExp-Argumente von replace/split/match), Duktape-Objekt
#     (fin/gc/act), Abschnitt B (escape/substr) und die Default-
#     Allokatoren (script_engine.c bringt eigene). JSON bleibt (log von Objekten);
#     Finalizer bleiben: ohne DUK_USE_FINALIZER_SUPPORT baut 2.7.0 nicht (duk_push_heapptr).
# Nur bei einem Duktape-Update erneut ausfuehren; das Ergebnis ist eingecheckt.
# Voraussetzung: docker (Python-2-Container, siehe unten).
#
#   tools/vendor_duktape.sh <pfad/zu/duktape-2.7.0.tar.xz>
set -euo pipefail
TARBALL="${1:?Tarball duktape-2.7.0.tar.xz angeben}"
EXPECT_SHA="90f8d2fa8b5567c6899830ddef2c03f3c27960b11aca222fa17aa7ac613c2890"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
DST="$HERE/src/components/scripting/duktape"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "$EXPECT_SHA  $TARBALL" | sha256sum -c - >/dev/null || { echo "FEHLER: SHA-256 des Tarballs stimmt nicht"; exit 1; }
tar -xJf "$TARBALL" -C "$WORK"
SRC="$WORK/duktape-2.7.0"

# Die Duktape-2.7.0-Werkzeuge sind Python-2-Skripte (bytes/str-Mischung);
# lokal gibt es nur Python 3 -> Lauf im Container python:2.7-slim (+PyYAML).
# Genutzt wird ausschliesslich der Original-Tarball (SHA-256 oben geprueft).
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
