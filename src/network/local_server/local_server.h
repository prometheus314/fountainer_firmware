// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_server — lokaler WSS-Server auf dem Geraet (firmware_server.md).
 *
 * wss://<geraete-ip>:4443/ws, Subprotocol "fountain", mTLS erzwungen
 * (Root-CA verifiziert Client-Zertifikate). Der ESP32 bleibt logisch das
 * Fountain-DEVICE: pro akzeptierter Verbindung startet ER den hello-
 * Handshake; der Wartungs-Client spielt die Fountain-SERVER-Rolle.
 *
 * Lebenszyklus: local_server_init() einmal beim Boot; Start/Stop haengt am
 * WLAN (EVT_WLAN_CONNECTED/DISCONNECTED). Read-only-Phase: dp_write/
 * command/log_read beantwortet die Session automatisch mit "rejected"
 * (NULL-Callbacks in der lokalen fp_config_t).
 *
 * UPDATE (AP5 control parity): the read-only phase above is history —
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
#define LOCAL_IDLE_TIMEOUT_US  (300 * 1000 * 1000LL)   /* 5 min ohne Frame */

/* Einmal beim Boot (nach factory_config/task_com-Init, vor wd_start):
 * legt Slots/Queues/Pool an und abonniert die WLAN-Events. */
esp_err_t local_server_init(void);

/* TX-Pfad fuer die Protokollschicht (AP5): serialisiert ueber den
 * httpd-Task (ein TX-Owner pro Socket, §41); die Verbindungs-Generation der
 * Session entwertet Sends an einen inzwischen neu belegten Slot. Copies the
 * JSON; callable from any task; false when the server is stopped or the
 * connection generation changed. */
bool local_server_session_send(local_session_t *s, const char *json);
/* Force-close a session via httpd (socket close -> free_ctx -> worker cleanup).
 * Idempotent while already closing. Used by local_protocol on protocol errors. */
void local_server_session_close(local_session_t *s);
