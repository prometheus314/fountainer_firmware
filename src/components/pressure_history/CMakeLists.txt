# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Druck-Historie: 1-Hz-Messwertring (drucksensor_datenstruktur.md) —
# lueckenlose Protokollierung mit Server-Nachlese via history_read/
# history_batch (clientside_protocol + task_com). pressure_ring.c ist pur
# (host-getestet in test/host/test_pressure_ring.c).
idf_component_register(
    SRCS "src/pressure_ring.c" "src/pressure_history.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer
)
