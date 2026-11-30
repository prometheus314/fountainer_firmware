# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Pressure history: 1 Hz sample ring (pressure_sensor_data_structure.md) —
# gapless recording with server catch-up via history_read/
# history_batch (clientside_protocol + task_com). pressure_ring.c is pure
# (host-tested in test/host/test_pressure_ring.c).
idf_component_register(
    SRCS "src/pressure_ring.c" "src/pressure_history.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer
)
