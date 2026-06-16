# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# ESP-IDF-Komponente: clientside_protocol (Fountain v2.2 Protokoll-Client)
idf_component_register(
    SRCS
        "src/fountain_msgs.c"   # generiert aus fountain_proto_schema/schema.py
        "src/fp_auth.c"
        "src/fp_envelope.c"
        "src/fp_session.c"
        "src/fp_ws.c"
        "src/fp_task.c"
    INCLUDE_DIRS "include"
    REQUIRES json mbedtls esp_websocket_client esp_event esp_timer
)
