#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer firmware: developer flash.
#
#   ./flash.sh        build env esp32s3 (with version guard), flash via USB,
#                     start the serial monitor
#   ./flash.sh ota    run ./build.sh and place the image with ./OTA_update.sh
#                     at the local fountainer_server
set -e

PIO=~/.platformio/penv/bin/pio
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
# pio is called without -d: always work in the project directory.
cd "$PROJECT_DIR"
# Build directory as in build.sh (PLATFORMIO_BUILD_DIR / PLATFORMIO_WORKSPACE_DIR).
PIO_BUILD="${PLATFORMIO_BUILD_DIR:-${PLATFORMIO_WORKSPACE_DIR:-$PROJECT_DIR/.pio}/build}"

# OTA deployment goes through the dedicated scripts (relative paths,
# local fountainer_server as a sibling checkout):
#   ./build.sh + ./OTA_update.sh
VERSION=$(tr -d '[:space:]' < "$PROJECT_DIR/version.txt")

# ------------------------------------------------------------
# Version guard against the build trap:
# version.txt is only read at CMake configure time; an incremental
# PlatformIO build does NOT always pick up a changed version -> the .bin
# then reports an old version -> the server offers the same OTA forever.
# embedded_version() reads the version actually embedded directly from the
# app descriptor (esp_app_desc_t.version, char[32] @ offset 0x30 of the app image).
# build_versioned() builds, checks, and forces a clean rebuild on mismatch.
# ------------------------------------------------------------
# Print the embedded version (esp_app_desc_t.version) of image $1.
embedded_version() {
    dd if="$1" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'
}

# Build environment $1 and make sure the image carries version.txt
# (clean rebuild on mismatch; abort if it persists).
build_versioned() {
    local env="$1"
    local bin="$PIO_BUILD/${env}/firmware.bin"

    echo "==> Building firmware (env=${env}, version.txt=v${VERSION})..."
    "$PIO" run -e "$env"

    if [ "$(embedded_version "$bin")" != "$VERSION" ]; then
        echo "!!  Embedded version ($(embedded_version "$bin")) != version.txt (${VERSION})."
        echo "!!  Incremental build did not pick up version.txt -> clean rebuild."
        "$PIO" run -e "$env" --target clean
        "$PIO" run -e "$env"
    fi

    local got
    got="$(embedded_version "$bin")"
    if [ "$got" != "$VERSION" ]; then
        echo "ERROR: firmware reports '${got}', expected '${VERSION}'. Aborting." >&2
        exit 1
    fi
    echo "==> Version verified: embedded=${got} == version.txt=${VERSION}"
}

# ------------------------------------------------------------
# Mode "ota": build the firmware and deploy it to the server
# No argument: USB flash + serial monitor
# ------------------------------------------------------------

if [ "$1" = "ota" ]; then
    "$PROJECT_DIR/build.sh"
    "$PROJECT_DIR/OTA_update.sh" "$PROJECT_DIR/binary/fountain-${VERSION}.bin"
else
    build_versioned esp32s3

    echo "==> Flashing via USB..."
    "$PIO" run -e esp32s3 --target upload

    echo "==> Waiting for USB reconnect..."
    sleep 2
    echo "==> Starting serial monitor (Ctrl+C to quit)..."
    "$PIO" device monitor
fi
