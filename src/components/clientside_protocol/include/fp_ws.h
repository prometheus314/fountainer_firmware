// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_ws — esp_websocket_client wrapper (wss:// + CA pinning + Bearer header).
 * ESP-IDF-specific (not host-compilable). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "fountain_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Transport events delivered to the owner (fp_task.c on_ws), in the IDF
 * websocket client task context. */
typedef enum { FP_WS_CONNECTED, FP_WS_DATA, FP_WS_DISCONNECTED } fp_ws_event_t;

/* data/len valid only for FP_WS_DATA (fully reassembled text frame, NUL-terminated). */
typedef void (*fp_ws_event_cb)(fp_ws_event_t ev, const char *data, size_t len,
                               void *user);

typedef struct fp_ws_s fp_ws_t;   /* opaque; defined in fp_ws.c */

/* Create the IDF client from cfg (URI, bearer header, mTLS); no connect yet.
 * NULL on failure. cb/user receive the events above. */
fp_ws_t *fp_ws_create(const fp_config_t *cfg, fp_ws_event_cb cb, void *user);
bool     fp_ws_start(fp_ws_t *ws);     /* start the client task (async connect) */
bool     fp_ws_restart(fp_ws_t *ws);   /* watchdog: stop + start (recovers a wedged client) */
/* Send one text frame; false when disconnected or after a 10-s send timeout.
 * Call from a task other than the client task (fp_task.c tx_task_fn). */
bool     fp_ws_send(fp_ws_t *ws, const char *json);   /* text frame */
void     fp_ws_destroy(fp_ws_t *ws);   /* stop + free (unused at runtime) */

#ifdef __cplusplus
}
#endif
