#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer firmware: tests + complete, signed build.
# Order — every step stops on error:
#
#   1. Host tests (gcc, without IDF):  test/host/run.sh
#        pump_manager, link_score, log_ring, pressure_ring, co_core,
#        datapoints, module, device, network and component tests
#      + protocol component: src/components/clientside_protocol/test/host
#      + scripting (test/host/scripting) + web_ui (test/host/web_ui)
#   2. OTA image (env esp32s3_ota, signed) with version guard -> binary/
#   3. Board (only if /dev/ttyUSB0 exists and not --no-hw):
#        flash env esp32s3_test (-DFW_SELFTEST=1), evaluate the on-target
#        self-test via the serial console (tools/selftest_monitor.py,
#        expects "SELFTEST PASS")
#   4. Pressure simulator (simulator/, needs ../fountainer_client_framework):
#        CMake build out-of-tree + ctest (unit + dry-run smoke of all scenarios)
#
#   ./build.sh [--no-tests] [--no-hw] [--no-sim] [--no-fw] [--port /dev/ttyUSB0]
#
# The image flashed in step 3 is a TEST firmware (self-test at boot); for
# production/OTA only binary/fountain-<version>.bin counts.
# Never flash the production pump (192.168.1.51) — this script
# only flashes via USB to the locally connected board.
#
# Version guard: version.txt is only embedded at CMake configure time;
# an incremental build can write a stale version into the image ->
# the server would offer the same OTA forever. The guard reads the
# version ACTUALLY embedded from the app descriptor and forces a
# clean rebuild on mismatch.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
PIO="${PIO:-$HOME/.platformio/penv/bin/pio}"
PY="${PY:-$HOME/.platformio/penv/bin/python}"
ENV="esp32s3_ota"
TEST_ENV="esp32s3_test"
# Build directory: PLATFORMIO_BUILD_DIR / PLATFORMIO_WORKSPACE_DIR are honoured
# (e.g. out-of-tree when the project lives on a noexec mount).
PIO_BUILD="${PLATFORMIO_BUILD_DIR:-${PLATFORMIO_WORKSPACE_DIR:-$PROJECT_DIR/.pio}/build}"
BIN="$PIO_BUILD/$ENV/firmware.bin"
OUT_DIR="$PROJECT_DIR/binary"
PORT="/dev/ttyUSB0"
RUN_TESTS=1; RUN_HW=1; RUN_SIM=1; RUN_FW=1

while [ $# -gt 0 ]; do
    case "$1" in
        --no-tests) RUN_TESTS=0 ;;
        --no-hw)    RUN_HW=0 ;;
        --no-sim)   RUN_SIM=0 ;;
        --no-fw)    RUN_FW=0 ;;
        --port)     PORT="$2"; shift ;;
        -h|--help)  sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

VERSION=$(tr -d '[:space:]' < "$PROJECT_DIR/version.txt")
STEP=0
# Print a numbered step heading.
step() { STEP=$((STEP + 1)); echo; echo "==> [$STEP] $*"; }

# ---- 1. Host tests ---------------------------------------------------------
if [ "$RUN_TESTS" = 1 ]; then
    step "Host tests (gcc)"
    bash "$PROJECT_DIR/test/host/run.sh"
    step "Host tests protocol component (fp_auth golden vector, session)"
    bash "$PROJECT_DIR/src/components/clientside_protocol/test/host/run_host_tests.sh"
    step "Host tests scripting component (store, commands, Script_* mirror)"
    bash "$PROJECT_DIR/test/host/scripting/run_scripting.sh"
    step "Host tests web_ui component (Base64, basic auth, lockout)"
    bash "$PROJECT_DIR/test/host/web_ui/run_web_ui.sh"
    step "Host tests logging extensions (repeat suppression)"
    bash "$PROJECT_DIR/test/host/logging/run_logging.sh"
    step "Tests of the build/production tools (tools/test_tools.py)"
    (cd "$PROJECT_DIR" && "$PY" -B -m unittest tools/test_tools.py)
fi

# ---- 2. OTA image ------------------------------------------------------------
# Embedded version (esp_app_desc_t.version, char[32] @ 0x30) of image $1.
embedded_version() { dd if="$1" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'; }

if [ "$RUN_FW" = 1 ]; then
    step "Firmware build (env=$ENV, version.txt=v$VERSION)"
    "$PIO" run -e "$ENV" -d "$PROJECT_DIR"

    if [ "$(embedded_version "$BIN")" != "$VERSION" ]; then
        echo "!!  Embedded version ($(embedded_version "$BIN")) != version.txt ($VERSION)"
        echo "!!  -> clean rebuild (incremental build did not pick up version.txt)"
        "$PIO" run -e "$ENV" -d "$PROJECT_DIR" --target clean
        "$PIO" run -e "$ENV" -d "$PROJECT_DIR"
    fi
    GOT="$(embedded_version "$BIN")"
    if [ "$GOT" != "$VERSION" ]; then
        echo "ERROR: firmware reports '$GOT', expected '$VERSION'. Aborting." >&2
        exit 1
    fi
    mkdir -p "$OUT_DIR"
    TARGET="$OUT_DIR/fountain-$VERSION.bin"
    cp "$BIN" "$TARGET"
    echo "    OK: version $VERSION verified and stored: $TARGET"
fi

# ---- 3. Board: flash test firmware + self-test ----------------------------------
if [ "$RUN_TESTS" = 1 ] && [ "$RUN_HW" = 1 ]; then
    if [ -e "$PORT" ]; then
        step "Board $PORT: flash test firmware (env=$TEST_ENV, FW_SELFTEST)"
        # Same version guard as for the OTA image: an incremental build of
        # the test env can carry a stale version.txt (observed: the device
        # reported 4.43.0 with 4.44.0 code).
        TEST_BIN="$PIO_BUILD/$TEST_ENV/firmware.bin"
        "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR"
        if [ "$(embedded_version "$TEST_BIN")" != "$VERSION" ]; then
            echo "!!  Test env: embedded version ($(embedded_version "$TEST_BIN")) != $VERSION -> clean rebuild"
            "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR" --target clean
            "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR"
        fi
        [ "$(embedded_version "$TEST_BIN")" = "$VERSION" ] || { echo "ERROR: test firmware reports '$(embedded_version "$TEST_BIN")'" >&2; exit 1; }
        "$PIO" run -e "$TEST_ENV" -d "$PROJECT_DIR" -t upload --upload-port "$PORT"
        step "Board: evaluate on-target self-test"
        "$PY" "$PROJECT_DIR/tools/selftest_monitor.py" --port "$PORT" --timeout 120
        echo "    OK: SELFTEST PASS"
    else
        echo
        echo "==> Board: $PORT not present — on-target self-test skipped (implicit --no-hw)"
    fi
fi

# ---- 4. Pressure simulator -------------------------------------------------------
if [ "$RUN_TESTS" = 1 ] && [ "$RUN_SIM" = 1 ]; then
    FW_DIR="$PROJECT_DIR/../fountainer_client_framework"
    if [ -d "$FW_DIR" ] && command -v cmake >/dev/null; then
        step "Build + test pressure simulator (simulator/)"
        SIM_BUILD="${FOUNTAINER_BUILD_DIR:-$HOME/.cache/fountainer_build}/simulator"
        GEN=(); command -v ninja >/dev/null && GEN=(-G Ninja)
        cmake -S "$PROJECT_DIR/simulator" -B "$SIM_BUILD" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Release >/dev/null
        cmake --build "$SIM_BUILD" --parallel
        (cd "$SIM_BUILD" && ctest -R '^sim_' --output-on-failure)
    else
        echo
        echo "==> Simulator skipped (fountainer_client_framework or cmake missing)"
    fi
fi

echo
echo "==> DONE."
[ "$RUN_FW" = 1 ] && echo "    Deployment: ./OTA_update.sh binary/fountain-$VERSION.bin"
exit 0
