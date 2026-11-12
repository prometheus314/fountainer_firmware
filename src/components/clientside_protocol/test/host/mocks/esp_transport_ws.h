// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for esp_transport_ws.h (test/host only): WebSocket opcodes
 * with their RFC 6455 values, as in ESP-IDF. */
#pragma once

typedef enum {
    WS_TRANSPORT_OPCODES_CONT   = 0x00,
    WS_TRANSPORT_OPCODES_TEXT   = 0x01,
    WS_TRANSPORT_OPCODES_BINARY = 0x02,
    WS_TRANSPORT_OPCODES_CLOSE  = 0x08,
    WS_TRANSPORT_OPCODES_PING   = 0x09,
    WS_TRANSPORT_OPCODES_PONG   = 0x0a,
} ws_transport_opcodes_t;
