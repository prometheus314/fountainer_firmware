// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include "cJSON.h"

/* =============================================================
 * ota_task module — performs an OTA update when the server sends a
 * (verified) ota_available. Runs in its own
 * FreeRTOS task so the session/heartbeats do not block.
 *
 * The source of the metadata (url, target_version, sha256, size, crc32) is the
 * server-attested ota_available message (scope=control, MAC checked).
 * Progress/result is reported via fountain_proto_ota_status_send().
 * ============================================================= */

/* Starts the OTA download/flash based on the ota_available message.
 * `pstOtaMsg` is read only during the call (fields are copied). */
/* Context: called from the WS client task (task_com cb_on_ota) while the
 * protocol session mutex is held — must not block. Refuses on a POOR link or
 * a missing url (ota_status "failed" + fountain_proto_ota_failed_note),
 * otherwise spawns the one-shot "ota" task. */
void ota_start(const cJSON *pstOtaMsg);
