// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

/* =============================================================
 * task_com module — runs as a FreeRTOS task ("task" in the name).
 * Performs the actual communication with the Linux server:
 *   - manage esp_websocket_client (own internal task for TLS/frames)
 *   - connection/negotiation flow (hello -> hello_ack -> negotiate)
 *   - single TX path via a tx_queue (no concurrent sends)
 *   - decode incoming (protocol_com) and dispatch (e.g. to command)
 *   - NEGOTIATED gate: app messages only after successful negotiation
 *
 * Patterns: STATE (connection flow via protocol_com),
 *           PRODUCER/CONSUMER (tx_queue), OBSERVER consumer (wlan state CB).
 *
 * CURRENT STRUCTURE (the list above describes the historical in-module
 * design): WebSocket, handshake, HMAC auth, TX queue and dispatch now live
 * in the reusable component clientside_protocol (fp_ws/fp_session/fp_task).
 * task_com only (a) builds the fp_config_t with identity, TLS material and
 * the integration callbacks, (b) starts the component once WLAN is up
 * (com_starter task) and (c) exports the shared application logic below
 * for the local maintenance session (local_protocol.c) and the CANopen
 * SDO path (canopen_task.c). Callback contexts: see task_com.c header.
 * ============================================================= */

/* Build the long-lived protocol configuration and arm the WLAN-gated start of
 * the clientside_protocol component (starter task + wlan_com observer). Call
 * once from main_init after wlan_com_init; false = task/semaphore creation
 * failed (fatal). */
bool task_com_start(void);

/* Session-progress hook (injected by main): called ~1/s while the protocol
 * session is negotiated & running — feeds the WD_SESSION heartbeat without
 * the network layer knowing the watchdog channel IDs (main knowledge). */
void task_com_alive_hook_set(void (*pfnAlive)(void));

/* Embedded TLS material (NULL when not provisioned -> plaintext fallback).
 * Shared with ota_task for the https firmware download (mutual TLS). */
const char *task_com_tls_ca_get(void);
const char *task_com_tls_client_cert_get(void);
const char *task_com_tls_client_key_get(void);

/* Shared application logic for dp_write/command/log_read — WITHOUT
 * power_mgmt_activity_note and without cloud session state. The local
 * maintenance session (local_protocol.c) thus uses exactly the same semantics
 * as the cloud (identical feature set) without breaking the isolation
 * contract (no keep-awake, no cloud events, no on-change baseline).
 * Signatures of the last two = fp_config callbacks (can be wired directly). */
/* Apply a VERIFIED dp_write batch (dp = the "dp" object): atomic dp_write_batch
 * plus the command points Network_Save (executed after the batch) and
 * Log_Command. Fills result_out: status applied/rejected, errors, readback,
 * warning nvs_save_failed, network_save. Callers: cloud (WS task), local
 * session (worker task), CANopen SDO write (CAN task). */
void task_com_apply_dp_write(const cJSON *dp, cJSON *result_out);
/* Apply a VERIFIED protocol command message (command/target_state/
 * duration_steps): link_fault here, everything else via command module.
 * result_out: status applied, or rejected + error unknown_command/not_permitted. */
void task_com_apply_command(const cJSON *cmd_msg, cJSON *result_out);
/* fp_config_t.fill_log_batch: log_batch body from the RAM ring (since_seq) or
 * the previous-boot flash slot (prev_boot); byte-budgeted (24 KB / 4 KB POOR). */
void task_com_fill_log_batch(cJSON *body_out, uint32_t since_seq,
                             uint8_t min_level, uint16_t max_records,
                             bool prev_boot, void *user);
/* fp_config_t.on_log_ack_prev: release the previous-boot flash slot. */
bool task_com_log_ack_prev(uint32_t boot_id, void *user);
/* fp_config_t.fill_history_batch: pressure samples with seq > since_seq (max
 * 120) as [seq,ts_ms,mbar,status] rows + ring cursor metadata. */
void task_com_fill_history_batch(cJSON *body_out, uint32_t since_seq,
                                 uint32_t max_samples, void *user);
