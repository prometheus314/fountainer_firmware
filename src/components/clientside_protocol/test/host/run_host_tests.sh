#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Host-Testrunner fuer clientside_protocol (fp_auth / fp_session / ...).
#
# WARUM dieses Skript: Die Tests brauchen cJSON + mbedTLS. Ein naiver Build
# gegen die System-Runtime-Lib (libmbedcrypto.so.7) mit den Espressif-mbedTLS-
# HEADERN mischt zwei ABIs — das kompiliert und LINKT, produziert aber einen
# stillen FALSCHEN Hash (SHA256-Kontext-Layout weicht ab) und der Golden-Test
# meldet dann faelschlich MISMATCH. Dieses Skript baut cJSON UND mbedTLS aus
# EINER Quelle (der PlatformIO-ESP-IDF-Toolchain), sodass Header und Code
# zueinander passen. Alternativ (USE_SYSTEM=1) gegen die System-Dev-Pakete.
#
# Aufruf:  ./run_host_tests.sh
#          SAN=1 ./run_host_tests.sh   (zusaetzlich ASan/UBSan — findet Leaks,
#                                       Pufferueberlaeufe und UB in Code + Tests)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CP="$(cd "$HERE/../.." && pwd)"          # clientside_protocol/
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Von hier aus arbeiten, damit die relativen Quell-/Include-Pfade
# (include/, src/…) unabhaengig vom Aufruf-CWD stimmen.
cd "$CP"

INC=(-Iinclude)
SANFLAGS=()
if [ "${SAN:-0}" = "1" ]; then
    SANFLAGS=(-g -fsanitize=address,undefined -fno-sanitize-recover=undefined)
    echo "== Sanitizer: ASan + UBSan aktiv =="
fi
CJSON_SRC=()
MB_OBJS=()
LIBS=()

if [ "${USE_SYSTEM:-0}" = "1" ]; then
    echo "== Modus: System-Dev-Pakete (libcjson-dev / libmbedtls-dev) =="
    INC+=(-I/usr/include/cjson)
    LIBS=(-lcjson -lmbedcrypto)
else
    PIO_PKGS="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages"
    # cJSON in einem installierten IDF finden. Achtung: seit IDF 6 gibt es
    # components/json nicht mehr — das Projekt ist auf IDF 5.5.x gepinnt
    # (platformio.ini: espressif32@6.13.0 -> framework-espidf@3.5xxxx),
    # deshalb alle framework-espidf*-Verzeichnisse absuchen.
    CJDIR=""
    for d in "$PIO_PKGS"/framework-espidf*/components/json/cJSON; do
        [ -f "$d/cJSON.c" ] && CJDIR="$d" && break
    done
    MBROOT="$(find "$PIO_PKGS" -type d -path '*mbedtls/repo' 2>/dev/null | head -1)"
    [ -n "$CJDIR" ] || { echo "FEHLER: cJSON-Quelle in keinem framework-espidf* gefunden (IDF 5.5.x installiert?)" >&2; exit 1; }
    [ -n "$MBROOT" ]        || { echo "FEHLER: mbedTLS-Quelle in der Toolchain nicht gefunden." >&2; exit 1; }
    echo "== Modus: Toolchain-Quellen =="
    echo "   cJSON  : $CJDIR"
    echo "   mbedTLS: $MBROOT"

    # Minimal-Config: nur HMAC-SHA256 + Base64, OHNE PSA-Crypto.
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
    DCFG="-DMBEDTLS_CONFIG_FILE=\"$CFG\""    # bleibt EIN argv-Element (kein eval)
    # Genau die Uebersetzungseinheiten fuer HMAC-SHA256 + Base64.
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

echo; echo "== 2) Session-Pfad (hello -> ota_check -> ota_none -> command -> Replay) =="
if gcc -Wall "${SANFLAGS[@]}" "${INC[@]}" "$HERE/test_session.c" \
       src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
       "${CJSON_SRC[@]}" "${MB_OBJS[@]}" "${LIBS[@]}" -o "$WORK/test_session"; then
    ( cd "$CP" && "$WORK/test_session" ) || FAIL=1
else
    FAIL=1
fi

# Baut und startet einen weiteren Test. $1 = Titel, $2 = Name des Binaries,
# Rest = Quellen und zusaetzliche Compiler-/Linker-Schalter.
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

echo
if [ "$FAIL" = "0" ]; then
    echo "== ALLE HOST-TESTS BESTANDEN =="
else
    echo "== HOST-TESTS FEHLGESCHLAGEN ==" >&2
fi
exit $FAIL
