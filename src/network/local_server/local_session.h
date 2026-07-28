// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_session — Session-Slots des lokalen WSS-Servers
 * (firmware_server.md §13-§14, §28, §56). Statisch allokiert; die Anzahl
 * ist der harte RAM-Poller (Umsetzungsplan: Start mit 2, 5 erst nach
 * Messkampagne).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "fp_session.h"
#include "local_rate_limit.h"

/* Gleichzeitige lokale Wartungs-Sessions. Default 1: ein Wartungsinterface
 * bedient in der Praxis einen Client; das haelt RAM frei (~18 KB je Session
 * mit MBEDTLS_DYNAMIC_BUFFER) und schliesst zwei gleichzeitige LOKALE
 * Schreiber kategorisch aus. Ueber -DLOCAL_SERVER_MAX_CLIENTS=<n> (1..5) zur
 * Build-Zeit hochsetzbar (M1: RAM ist der Engpass; >2 vor Release messen).
 * ACHTUNG bei 1: haengt ein Client half-open, ist das Geraet bis zum
 * Idle-Timeout (LOCAL_IDLE_TIMEOUT_US, 5 min) lokal nicht erreichbar. */
#ifndef LOCAL_SERVER_MAX_CLIENTS
#define LOCAL_SERVER_MAX_CLIENTS 1
#endif
#if (LOCAL_SERVER_MAX_CLIENTS < 1) || (LOCAL_SERVER_MAX_CLIENTS > 5)
#error "LOCAL_SERVER_MAX_CLIENTS muss zwischen 1 und 5 liegen (RAM/Handshake)."
#endif

/* Slot life cycle: FREE -> CONNECTED (ws_handler, httpd task) -> RUNNING
 * (local_protocol_on_frame after ota_none) -> CLOSING (on_sess_free, httpd
 * task) -> FREE (session_cleanup, worker task). */
typedef enum {
    LOCAL_SESSION_FREE = 0,
    LOCAL_SESSION_CONNECTED,      /* WS offen, Fountain-hello unterwegs   */
    LOCAL_SESSION_RUNNING,        /* Fountain-Session running (ota_none)  */
    LOCAL_SESSION_CLOSING,
} local_session_state_t;

/* One session slot (static array in local_server.c, index = slot number).
 *   active            slot claimed (set/cleared under the session-table lock)
 *   connection_id     generation from a global counter; descriptors and TX
 *                     jobs carrying an old id are ignored after a reconnect
 *   sockfd            httpd socket fd (TX target for httpd_ws_send_frame_async)
 *   state             local_session_state_t (see above)
 *   last_activity_us  last received text frame; idle timeout (5 min) base
 *   protocol          this connection's Fountain v2.2 session (nonces, seqs,
 *                     replay window) — zeroised in session_cleanup
 *   rate              token bucket (httpd task only)
 *   json_strikes      invalid JSON frames so far (3 -> close) */
typedef struct {
    bool     active;
    uint32_t connection_id;       /* Generation — entwertet alte Deskriptoren */
    int      sockfd;
    local_session_state_t state;
    int64_t  last_activity_us;

    fp_session_t       protocol;  /* eigener Fountain-State (AP5)          */
    local_rate_limit_t rate;

    uint8_t  json_strikes;        /* ungueltige Nachrichten (§33)          */
} local_session_t;

