// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_protocol — Fountain-Verarbeitung der lokalen Sessions (AP5).
 * Vom local_server-Worker aufgerufen; direkte Referenz (KEINE weak-Symbole:
 * in statischen Archiven wuerde das Objekt sonst nie gelinkt).
 */
#pragma once

#include "local_session.h"

/* All three run in the local_worker task (local_server.c worker_task). */

/* New connection accepted: bind fp_session to the shared local fp_config_t and
 * send hello (device role). Closes the session if the send fails. */
void local_protocol_on_open(local_session_t *s);
/* One received text frame (NUL-terminated JSON from the pool buffer): dispatch
 * via fp_session_message_handle; 3 invalid-JSON strikes close the session;
 * promotes the slot to RUNNING after ota_none. */
void local_protocol_on_frame(local_session_t *s, const char *json);
/* Slot is being released (diagnostics only; zeroisation is done by the caller). */
void local_protocol_on_close(local_session_t *s);
