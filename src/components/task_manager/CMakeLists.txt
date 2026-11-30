# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Task manager: generic lifecycle/periodic layer for cyclic application
# tasks (registration, fixed time grid, cooperative stop, cycle/stack
# monitoring reported through the event_manager).
idf_component_register(
    SRCS "src/task_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer event_manager
)
