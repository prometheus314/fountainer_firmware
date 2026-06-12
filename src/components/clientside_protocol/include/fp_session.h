// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_session — protocol state machine of the client side.
 *
 * Pure logic (no WebSocket, no FreeRTOS): handshake/negotiation, auth
 * (sign the session proof, verify incoming s2c control), dispatch to
 * the application callbacks and building the responses. The transport (sending) is
 * injected as a function pointer -> host-testable.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "fp_auth.h"
#include "fountain_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Transport: sends a JSON text frame. true on success. The text buffer is freed
 * by the session right after the call — implementations must copy it
 * (fp_task.c ws_send_adapter, local_protocol.c local_send_adapter). */
typedef bool (*fp_transport_send_t)(void *ctx, const char *json);

/* One session = one connection to a server-role peer (cloud: fp_task.c s_ctx;
 * local maintenance: one per local_session_t slot). Not thread-safe by itself —
 * the owner serialises all calls. */
typedef struct {
    const fp_config_t  *cfg;        /* application callbacks + identity (referenced) */
    fp_transport_send_t send;       /* injected transport                            */
    void               *send_ctx;   /* first argument of send                         */

    /* Runtime (per connection) */
    char        server_nonce[64];   /* from hello_ack; part of every MAC             */
    char        client_nonce[32];   /* base64(16 random bytes), sent in hello        */
    char        kid[16];            /* negotiated HMAC key id (hello_ack.auth_kid)   */
    fp_replay_t replay_s2c;     /* anti-replay of incoming signed s2c */
    long        c2s_seq;        /* signed c2s (session proof) */
    uint32_t    report_seq;     /* dp_report sequence */
    bool        negotiated;         /* hello_ack accepted (nonce/kid known)          */
    bool        running;        /* after ota_none */
} fp_session_t;

/* Bind config + transport once per fp_session_t (zeroes everything else). */
void fp_session_init(fp_session_t *s, const fp_config_t *cfg,
                     fp_transport_send_t send, void *send_ctx);
void fp_session_reset(fp_session_t *s);          /* per new connection */
void fp_session_close(fp_session_t *s);          /* connection end: wipes
                                                  * nonces/kid (zeroization) */

/* NOTE (multi-session): c2s request msg_ids are the literals "hello-1"/
 * "chk-1" — unique per CONNECTION, which is the protocol correlation scope.
 * A per-session counter is deliberately deferred (plan: firmware_server). */

/* Senders return false when the frame was not handed to the transport. */
bool fp_session_hello_send(fp_session_t *s);                 /* on WS connect */
/* Parse + dispatch one inbound frame; false only on invalid JSON. Runs the
 * fp_config_t callbacks synchronously in the caller's context. */
bool fp_session_message_handle(fp_session_t *s, const char *json);  /* on RX */
bool fp_session_heartbeat_send(fp_session_t *s, uint32_t uptime_s); /* running only */
bool fp_session_dp_report_send(fp_session_t *s, const char *in_reply_to); /* full */
bool fp_session_dp_changes_send(fp_session_t *s);   /* on-change (see cfg) */

/* State probes (plain reads; running implies negotiated). */
static inline bool fp_session_running(const fp_session_t *s) { return s->running; }
static inline bool fp_session_negotiated(const fp_session_t *s) { return s->negotiated; }

/* A FAILED/deferred OTA must not leave the session in the negotiated-but-
 * not-running limbo (no reports/heartbeats until the session watchdog
 * recovers it after 180 s): the update path ends here, normal operation
 * starts exactly as if the server had sent ota_none. */
static inline bool fp_session_ota_failed_note(fp_session_t *s)
{
    if (!s->negotiated || s->running) return false;
    s->running = true;
    return true;                      /* caller fires on_ready */
}

#ifdef __cplusplus
}
#endif
