# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Event-Manager: zentrale, entkoppelnde Verteilschicht fuer Systemereignisse
# (Publish/Subscribe ueber eine FreeRTOS-Queue + Dispatch-Task).
idf_component_register(
    SRCS "src/event_manager.c"
    INCLUDE_DIRS "include"
)
