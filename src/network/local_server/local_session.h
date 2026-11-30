// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_session — session slots of the local WSS server
 * (firmware_server.md §13-§14, §28, §56). Statically allocated; the count
 * is the hard RAM limiter (start with 2, 5 only after a measurement
 * campaign).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "fp_session.h"
#include "local_rate_limit.h"

/* Concurrent local maintenance sessions. Default 1: a maintenance interface
 * serves one client in practice; this keeps RAM free (~18 KB per session
 * with MBEDTLS_DYNAMIC_BUFFER) and categorically rules out two concurrent
 * LOCAL writers. Can be raised at build time via
 * -DLOCAL_SERVER_MAX_CLIENTS=<n> (1..5) (M1: RAM is the bottleneck; measure
 * >2 before a release). CAUTION with 1: if a client hangs half-open, the
 * device is locally unreachable until the idle timeout
 * (LOCAL_IDLE_TIMEOUT_US, 5 min). */
#ifndef LOCAL_SERVER_MAX_CLIENTS
#define LOCAL_SERVER_MAX_CLIENTS 1
#endif
#if (LOCAL_SERVER_MAX_CLIENTS < 1) || (LOCAL_SERVER_MAX_CLIENTS > 5)
#error "LOCAL_SERVER_MAX_CLIENTS must be between 1 and 5 (RAM/handshake)."
#endif

/* Slot life cycle: FREE -> CONNECTED (ws_handler, httpd task) -> RUNNING
 * (local_protocol_on_frame after ota_none) -> CLOSING (on_sess_free, httpd
 * task) -> FREE (session_cleanup, worker task). */
typedef enum {
    LOCAL_SESSION_FREE = 0,
    LOCAL_SESSION_CONNECTED,      /* WS open, Fountain hello in flight    */
    LOCAL_SESSION_RUNNING,        /* Fountain session running (ota_none)  */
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
    uint32_t connection_id;       /* generation — invalidates old descriptors */
    int      sockfd;
    local_session_state_t state;
    int64_t  last_activity_us;

    fp_session_t       protocol;  /* own Fountain state                    */
    local_rate_limit_t rate;

    uint8_t  json_strikes;        /* invalid messages (§33)                */
} local_session_t;

