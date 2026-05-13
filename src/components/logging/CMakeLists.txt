# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Logging: strukturierte, abschaltbare Diagnose-Records (RAM-Ring; Flash-Ebene
# folgt mit der logstore-Partition, siehe Logging_v1.md). Server-Pull ueber die
# Protokoll-Nachrichten log_read/log_batch (clientside_protocol + task_com).
idf_component_register(
    SRCS "src/log_ring.c" "src/logging_core.c" "src/logging_bridge.c" "src/logging_flash.c" "src/log_repeat.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer event_manager esp_partition
)
