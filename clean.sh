#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Fountainer firmware: delete the build artifacts of all PlatformIO environments
# (pio run --target clean). Can be called from any directory: ./clean.sh
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
~/.platformio/penv/bin/pio run -d "$PROJECT_DIR" --target clean
