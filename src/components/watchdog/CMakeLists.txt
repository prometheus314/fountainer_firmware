# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# App-Watchdog: kanalbasierte Fortschrittsueberwachung mit mehrstufiger
# Recovery, RTC-Reboot-Diagnose und Rebootschleifen-Bremse (Watchdog_v1.md).
# EINZIGER Entscheider ueber Recovery/Reboot; der ESP-IDF-TWDT (60 s, PANIC)
# bleibt als harte Rueckfallebene darunter.
idf_component_register(
    SRCS "src/app_watchdog.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer event_manager logging
)
