# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Task-Manager: generische Lifecycle-/Periodik-Schicht fuer zyklische
# Applikations-Tasks (Registrierung, festes Zeitraster, kooperatives Stoppen,
# Zyklus-/Stack-Ueberwachung mit Meldung ueber den event_manager).
idf_component_register(
    SRCS "src/task_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer event_manager
)
