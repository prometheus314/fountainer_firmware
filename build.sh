#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer Firmware: Tests + vollstaendiger, signierter Build.
# Reihenfolge — jeder Schritt stoppt bei Fehler:
#
#   1. Host-Tests (gcc, ohne IDF):  test/host/run.sh
#        pump_manager, link_score, log_ring, pressure_ring, co_core,
#        datapoints, Modul-, Geraete-, Netzwerk- und Komponententests
#      + Protokoll-Komponente: src/components/clientside_protocol/test/host
#      + scripting (test/host/scripting) + web_ui (test/host/web_ui)
#   2. OTA-Image (env esp32s3_ota, signiert) mit Versions-Guard -> binary/
#   3. Devkit (nur wenn /dev/ttyACM0 vorhanden und nicht --no-hw):
#        env esp32s3_test (-DFW_SELFTEST=1) flashen, On-Target-Selbsttest
#        ueber die serielle Konsole auswerten (tools/selftest_monitor.py,
#        erwartet "SELFTEST PASS")
#   4. Drucksimulator (simulator/, braucht ../fountainer_client_framework):
#        CMake-Build out-of-tree + ctest (Unit + Dry-Run-Smoke aller Szenarien)
#
#   ./build.sh [--no-tests] [--no-hw] [--no-sim] [--no-fw] [--port /dev/ttyACM0]
#
# Das Devkit-Image ist eine TEST-Firmware (Selbsttest beim Boot); fuer die
# Produktion/OTA zaehlt ausschliesslich binary/fountain-<version>.bin.
# Niemals auf die Produktionspumpe (192.168.1.51) flashen — dieses Skript
# flasht nur ueber USB auf das lokal angeschlossene Devkit.
#
# Versions-Guard: version.txt wird nur zur CMake-Configure-Zeit eingebettet;
# ein inkrementeller Build kann eine veraltete Version ins Image schreiben ->
# der Server wuerde dasselbe OTA endlos anbieten. Der Guard liest die
# TATSAECHLICH eingebettete Version aus dem App-Descriptor und erzwingt bei
# Abweichung einen Clean-Rebuild.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
PIO="${PIO:-$HOME/.platformio/penv/bin/pio}"
PY="${PY:-$HOME/.platformio/penv/bin/python}"
ENV="esp32s3_ota"
TEST_ENV="esp32s3_test"
# Build-Verzeichnis: PLATFORMIO_BUILD_DIR / PLATFORMIO_WORKSPACE_DIR werden beachtet
# (z. B. out-of-tree, wenn das Projekt auf einem noexec-Mount liegt).
PIO_BUILD="${PLATFORMIO_BUILD_DIR:-${PLATFORMIO_WORKSPACE_DIR:-$PROJECT_DIR/.pio}/build}"
BIN="$PIO_BUILD/$ENV/firmware.bin"
OUT_DIR="$PROJECT_DIR/binary"
PORT="/dev/ttyACM0"
RUN_TESTS=1; RUN_HW=1; RUN_SIM=1; RUN_FW=1

while [ $# -gt 0 ]; do
    case "$1" in
        --no-tests) RUN_TESTS=0 ;;
        --no-hw)    RUN_HW=0 ;;
        --no-sim)   RUN_SIM=0 ;;
        --no-fw)    RUN_FW=0 ;;
        --port)     PORT="$2"; shift ;;
        -h|--help)  sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unbekannte Option: $1" >&2; exit 2 ;;
    esac
    shift
done

VERSION=$(tr -d '[:space:]' < "$PROJECT_DIR/version.txt")
STEP=0
# Nummerierte Schrittueberschrift ausgeben.
step() { STEP=$((STEP + 1)); echo; echo "==> [$STEP] $*"; }

# ---- 1. Host-Tests ---------------------------------------------------------
if [ "$RUN_TESTS" = 1 ]; then
    step "Host-Tests (gcc)"
    bash "$PROJECT_DIR/test/host/run.sh"
    step "Host-Tests Protokoll-Komponente (fp_auth Goldvektor, Session)"
    bash "$PROJECT_DIR/src/components/clientside_protocol/test/host/run_host_tests.sh"
    step "Host-Tests Komponente scripting (Store, Kommandos, Script_*-Spiegel)"
    bash "$PROJECT_DIR/test/host/scripting/run_scripting.sh"
    step "Host-Tests Komponente web_ui (Base64, Basic-Auth, Lockout)"
    bash "$PROJECT_DIR/test/host/web_ui/run_web_ui.sh"
    step "Host-Tests Logging-Erweiterungen (Wiederholungs-Unterdrueckung)"
    bash "$PROJECT_DIR/test/host/logging/run_logging.sh"
    step "Tests der Build-/Fertigungswerkzeuge (tools/test_tools.py)"
    (cd "$PROJECT_DIR" && "$PY" -B -m unittest tools/test_tools.py)
fi

# ---- 2. OTA-Image ------------------------------------------------------------
# Eingebettete Version (esp_app_desc_t.version, char[32] @ 0x30) des Images $1.
embedded_version() { dd if="$1" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'; }

if [ "$RUN_FW" = 1 ]; then
    step "Firmware-Build (env=$ENV, version.txt=v$VERSION)"
    "$PIO" run -e "$ENV" -d "$PROJECT_DIR"

    if [ "$(embedded_version "$BIN")" != "$VERSION" ]; then
        echo "!!  Eingebettete Version ($(embedded_version "$BIN")) != version.txt ($VERSION)"
        echo "!!  -> Clean-Rebuild (inkrementeller Build hat version.txt nicht uebernommen)"
        "$PIO" run -e "$ENV" -d "$PROJECT_DIR" --target clean
        "$PIO" run -e "$ENV" -d "$PROJECT_DIR"
    fi
    GOT="$(embedded_version "$BIN")"
    if [ "$GOT" != "$VERSION" ]; then
        echo "FEHLER: Firmware meldet '$GOT', erwartet '$VERSION'. Abbruch." >&2
        exit 1
    fi
    mkdir -p "$OUT_DIR"
    TARGET="$OUT_DIR/fountain-$VERSION.bin"
    cp "$BIN" "$TARGET"
    echo "    OK: Version $VERSION verifiziert und abgelegt: $TARGET"
fi

# ---- 3. Devkit: Test-Firmware flashen + Selbsttest ------------------------------
if [ "$RUN_TESTS" = 1 ] && [ "$RUN_HW" = 1 ]; then
    if [ -e "$PORT" ]; then
        step "Devkit $PORT: Test-Firmware (env=$TEST_ENV, FW_SELFTEST) flashen"
        # Gleicher Versions-Guard wie beim OTA-Image: ein inkrementeller Build
        # des Test-Envs kann eine veraltete version.txt tragen (beobachtet:
        # Devkit meldete 4.43.0 mit 4.44.0-Code).
        TEST_BIN="$PIO_BUILD/$TEST_ENV/firmware.bin"
        "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR"
        if [ "$(embedded_version "$TEST_BIN")" != "$VERSION" ]; then
            echo "!!  Test-Env: eingebettete Version ($(embedded_version "$TEST_BIN")) != $VERSION -> Clean-Rebuild"
            "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR" --target clean
            "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR"
        fi
        [ "$(embedded_version "$TEST_BIN")" = "$VERSION" ] || { echo "FEHLER: Test-Firmware meldet '$(embedded_version "$TEST_BIN")'" >&2; exit 1; }
        "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR" -t upload --upload-port "$PORT"
        step "Devkit: On-Target-Selbsttest auswerten"
        "$PY" "$PROJECT_DIR/tools/selftest_monitor.py" --port "$PORT" --timeout 120
        echo "    OK: SELFTEST PASS"
    else
        echo
        echo "==> Devkit: $PORT nicht vorhanden — On-Target-Selbsttest uebersprungen (--no-hw implizit)"
    fi
fi

# ---- 4. Drucksimulator -----------------------------------------------------------
if [ "$RUN_TESTS" = 1 ] && [ "$RUN_SIM" = 1 ]; then
    FW_DIR="$PROJECT_DIR/../fountainer_client_framework"
    if [ -d "$FW_DIR" ] && command -v cmake >/dev/null; then
        step "Drucksimulator bauen + testen (simulator/)"
        SIM_BUILD="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/simulator"
        GEN=(); command -v ninja >/dev/null && GEN=(-G Ninja)
        cmake -S "$PROJECT_DIR/simulator" -B "$SIM_BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Release >/dev/null
        cmake --build "$SIM_BUILD" --parallel
        (cd "$SIM_BUILD" && ctest -R '^sim_' --output-on-failure)
    else
        echo
        echo "==> Simulator uebersprungen (fountainer_client_framework oder cmake fehlt)"
    fi
fi

echo
echo "==> FERTIG."
[ "$RUN_FW" = 1 ] && echo "    Deployment: ./OTA_update.sh binary/fountain-$VERSION.bin"
exit 0
