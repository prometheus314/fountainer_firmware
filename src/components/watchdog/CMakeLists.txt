# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# App watchdog: channel-based progress monitoring with multi-stage recovery,
# RTC reboot diagnostics and a reboot-loop brake (Watchdog_v1.md).
# The ONLY decision maker for recovery/reboot; the ESP-IDF TWDT (60 s, PANIC)
# stays below it as the hard fallback.
idf_component_register(
    SRCS "src/app_watchdog.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer event_manager logging
)
