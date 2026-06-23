#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Fountainer: OTA-Image zum Server deployen.
#
#   ./OTA_update.sh binary/fountain-4.30.0.bin
#
# Kopiert das angegebene Firmware-Image in den FIRMWARE_UPDATES-Ordner des
# Schwester-Projekts fountainer_server (relativer Pfad). Der Server scannt
# den Ordner und bietet das Image beim naechsten ota_check des Geraets an;
# ein Reboot-Kommando (Web-UI) stoesst den Zyklus sofort an.
#
# Sicherheitsnetze:
#   - prueft das ESP32-App-Image-Magic (0xE9)
#   - liest die EINGEBETTETE Version aus dem App-Descriptor und benennt die
#     Zieldatei danach (fountain-<version>.bin) — Dateiname und gemeldete
#     Version koennen damit nie auseinanderlaufen (Endlos-OTA-Falle)
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
DEST_DIR="$PROJECT_DIR/../fountainer_server/FIRMWARE_UPDATES"

if [ $# -ne 1 ]; then
    echo "Usage: $0 <firmware.bin>   (z. B. binary/fountain-4.30.0.bin)" >&2
    exit 1
fi

SRC="$1"
[ -f "$SRC" ] || { echo "FEHLER: Datei '$SRC' nicht gefunden." >&2; exit 1; }
[ -d "$DEST_DIR" ] || { echo "FEHLER: Zielordner '$DEST_DIR' fehlt (fountainer_server ausgecheckt?)." >&2; exit 1; }

# ESP32-App-Image beginnt mit dem Magic-Byte 0xE9.
MAGIC=$(dd if="$SRC" bs=1 count=1 2>/dev/null | od -An -tx1 | tr -d ' ')
[ "$MAGIC" = "e9" ] || { echo "FEHLER: '$SRC' ist kein ESP32-App-Image (Magic 0x$MAGIC != 0xe9)." >&2; exit 1; }

# Eingebettete Version aus dem App-Descriptor (char[32] @ Offset 0x30).
VERSION=$(dd if="$SRC" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0')
[ -n "$VERSION" ] || { echo "FEHLER: keine eingebettete Version im Image gefunden." >&2; exit 1; }

BASENAME=$(basename "$SRC")
TARGET="$DEST_DIR/fountain-$VERSION.bin"
if [ "$BASENAME" != "fountain-$VERSION.bin" ]; then
    echo "HINWEIS: Dateiname '$BASENAME' != eingebettete Version -> Ziel heisst fountain-$VERSION.bin"
fi

cp "$SRC" "$TARGET"
echo "==> Deployed: $TARGET (eingebettete Version: $VERSION)"
echo "==> Der Server bietet das Update beim naechsten Geraet-Connect an"
echo "    (sofort ausloesen: Reboot-Kommando im Web-UI, Port 8010)."
