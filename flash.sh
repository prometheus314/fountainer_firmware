#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer Firmware: Entwickler-Flash.
#
#   ./flash.sh        env esp32s3 bauen (mit Versions-Guard), per USB flashen,
#                     seriellen Monitor starten
#   ./flash.sh ota    ./build.sh ausfuehren und das Image mit ./OTA_update.sh
#                     beim lokalen fountainer_server ablegen
set -e

PIO=~/.platformio/penv/bin/pio
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
# pio wird ohne -d gerufen: immer im Projektverzeichnis arbeiten.
cd "$PROJECT_DIR"
# Build-Verzeichnis wie in build.sh (PLATFORMIO_BUILD_DIR / PLATFORMIO_WORKSPACE_DIR).
PIO_BUILD="${PLATFORMIO_BUILD_DIR:-${PLATFORMIO_WORKSPACE_DIR:-$PROJECT_DIR/.pio}/build}"

# OTA-Deployment laeuft ueber die dedizierten Skripte (relative Pfade,
# lokaler fountainer_server als Schwester-Checkout):
#   ./build.sh + ./OTA_update.sh
VERSION=$(tr -d '[:space:]' < "$PROJECT_DIR/version.txt")

# ------------------------------------------------------------
# Version-Guard gegen die Build-Falle:
# version.txt wird nur zur CMake-Configure-Zeit gelesen; ein inkrementeller
# PlatformIO-Build uebernimmt eine geaenderte Version NICHT immer -> die .bin
# meldet dann eine alte Version -> der Server bietet dasselbe OTA endlos an.
# embedded_version() liest die tatsaechlich eingebettete Version direkt aus dem
# App-Descriptor (esp_app_desc_t.version, char[32] @ Offset 0x30 des App-Images).
# build_versioned() baut, prueft, und erzwingt bei Abweichung einen Clean-Rebuild.
# ------------------------------------------------------------
# Eingebettete Version (esp_app_desc_t.version) des Images $1 ausgeben.
embedded_version() {
    dd if="$1" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'
}

# Environment $1 bauen und sicherstellen, dass das Image version.txt traegt
# (bei Abweichung Clean-Rebuild, bleibt sie bestehen: Abbruch).
build_versioned() {
    local env="$1"
    local bin="$PIO_BUILD/${env}/firmware.bin"

    echo "==> Baue Firmware (env=${env}, version.txt=v${VERSION})..."
    "$PIO" run -e "$env"

    if [ "$(embedded_version "$bin")" != "$VERSION" ]; then
        echo "!!  Eingebettete Version ($(embedded_version "$bin")) != version.txt (${VERSION})."
        echo "!!  Inkrementeller Build hat version.txt nicht uebernommen -> Clean-Rebuild."
        "$PIO" run -e "$env" --target clean
        "$PIO" run -e "$env"
    fi

    local got
    got="$(embedded_version "$bin")"
    if [ "$got" != "$VERSION" ]; then
        echo "FEHLER: Firmware meldet '${got}', erwartet '${VERSION}'. Abbruch." >&2
        exit 1
    fi
    echo "==> Version verifiziert: eingebettet=${got} == version.txt=${VERSION}"
}

# ------------------------------------------------------------
# Modus: "ota" → Firmware bauen und per SCP auf den Server laden
# Kein Argument → USB-Flash + serieller Monitor (wie bisher)
# ------------------------------------------------------------

if [ "$1" = "ota" ]; then
    "$PROJECT_DIR/build.sh"
    "$PROJECT_DIR/OTA_update.sh" "$PROJECT_DIR/binary/fountain-${VERSION}.bin"
else
    build_versioned esp32s3

    echo "==> Flashen via USB..."
    "$PIO" run -e esp32s3 --target upload

    echo "==> Warte auf USB-Reconnect..."
    sleep 2
    echo "==> Starte seriellen Monitor (Ctrl+C zum Beenden)..."
    "$PIO" device monitor
fi
