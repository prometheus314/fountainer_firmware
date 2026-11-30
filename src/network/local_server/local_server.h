// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_server — local WSS server on the device (firmware_server.md).
 *
 * wss://<device-ip>:4443/ws, subprotocol "fountain", mTLS enforced
 * (root CA verifies client certificates). Logically the ESP32 remains the
 * Fountain DEVICE: for every accepted connection IT starts the hello
 * handshake; the maintenance client plays the Fountain SERVER role.
 *
 * Life cycle: local_server_init() once at boot; start/stop follows the
 * WLAN (EVT_WLAN_CONNECTED/DISCONNECTED). Read-only phase: the session
 * answers dp_write/command/log_read automatically with "rejected"
 * (NULL callbacks in the local fp_config_t).
 *
 * UPDATE (control parity): the read-only phase above is history —
 * local_protocol.c now wires on_dp_write/on_command/fill_log_batch/
 * on_log_ack_prev/fill_history_batch to the shared task_com_apply_* logic,
 * so a local session has the full cloud feature set (same HMAC key, per-
 * connection nonces). Still NULL: on_ready/on_session_lost/on_alive/on_ota/
 * fill_changes (no cloud events, no watchdog feed, no on-change baseline).
 *
 * Tasks: httpd (prio 4) accepts/receives and is the only sender;
 * local_worker (prio 3) runs the Fountain protocol for all slots.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "local_session.h"

#define LOCAL_SERVER_PORT      4443
#define LOCAL_RX_QUEUE_DEPTH   8
#define LOCAL_IDLE_TIMEOUT_US  (300 * 1000 * 1000LL)   /* 5 min without a frame */

/* Once at boot (after factory_config/task_com init, before wd_start):
 * creates slots/queues/pool and subscribes to the WLAN events. */
esp_err_t local_server_init(void);

/* TX path for the protocol layer: serialised through the httpd task
 * (one TX owner per socket, §41); the session's connection generation
 * invalidates sends to a slot that was reassigned meanwhile. Copies the
 * JSON; callable from any task; false when the server is stopped or the
 * connection generation changed. */
bool local_server_session_send(local_session_t *s, const char *json);
/* Force-close a session via httpd (socket close -> free_ctx -> worker cleanup).
 * Idempotent while already closing. Used by local_protocol on protocol errors. */
void local_server_session_close(local_session_t *s);
