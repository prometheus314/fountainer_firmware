#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer Firmware: Build-Artefakte aller PlatformIO-Environments loeschen
# (pio run --target clean). Aufruf aus beliebigem Verzeichnis: ./clean.sh
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
~/.platformio/penv/bin/pio run -d "$PROJECT_DIR" --target clean
