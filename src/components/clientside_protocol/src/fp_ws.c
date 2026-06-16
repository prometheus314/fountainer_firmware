// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "fp_ws.h"

#include <stdio.h>      /* snprintf (was only available through IDF headers) */
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "esp_transport_ws.h"      /* WS_TRANSPORT_OPCODES_* */

/* fp_ws.c — thin wrapper around esp_websocket_client for the cloud connection.
 *
 * Owns exactly one client handle (the IDF client runs its own task "websocket_task"
 * that performs TLS, reconnects and dispatches events). This module translates the
 * IDF event stream into the three fp_ws_event_t events, reassembles fragmented text
 * frames into one NUL-terminated buffer, and offers start/restart/send/destroy.
 * It is used ONLY by fp_task.c (s_ctx.ws); the local maintenance server has its own
 * httpd-based transport. All callbacks run in the IDF websocket task context.
 */
static const char *TAG = "fp_ws";

/* Per-client state (one instance, allocated in fp_ws_create). */
struct fp_ws_s {
    esp_websocket_client_handle_t client;   /* IDF client handle (own task)       */
    fp_ws_event_cb cb;                      /* fp_task.c on_ws                    */
    void *user;                             /* cb user pointer (fp_ctx_t *)       */
    /* Reassembly of fragmented text frames */
    char  *rx;                              /* growable buffer, NUL-terminated    */
    size_t rx_len, rx_cap;                  /* bytes used / allocated             */
};

/* rx_reset — discard the partially reassembled frame (keeps the allocation).
 *
 * Called by: ws_event (frame start, frame complete, disconnect), fp_ws_restart
 */
static void rx_reset(fp_ws_t *w) { w->rx_len = 0; if (w->rx) w->rx[0] = '\0'; }

/* rx_append — append n bytes of a (fragmented) text frame to the rx buffer.
 *
 * Grows the buffer by doubling (start 512 B) so that the result stays NUL-terminated.
 * Returns false when realloc fails; the caller (ws_event) ignores that result, so an
 * OOM mid-frame delivers a truncated JSON (which then fails to parse in fp_session).
 * Called by: ws_event (WEBSOCKET_EVENT_DATA)
 */
static bool rx_append(fp_ws_t *w, const char *d, size_t n) {
    if (w->rx_len + n + 1 > w->rx_cap) {
        size_t nc = w->rx_cap ? w->rx_cap : 512;
        while (nc < w->rx_len + n + 1) nc *= 2;
        char *np = realloc(w->rx, nc);
        if (!np) return false;
        w->rx = np; w->rx_cap = nc;
    }
    memcpy(w->rx + w->rx_len, d, n);
    w->rx_len += n; w->rx[w->rx_len] = '\0';
    return true;
}

/* ws_event — IDF websocket event handler: map events, reassemble text frames.
 *
 * Runs in the IDF websocket client task (stack 8 KB, see fp_ws_create). CONNECTED
 * and DISCONNECTED are forwarded 1:1 (DISCONNECTED also drops a partial frame).
 * DATA: close frames (0x08) are ignored, only text (0x01) / continuation (0x00)
 * opcodes are collected (ping/pong/binary dropped); payload_offset == 0 starts a
 * new frame, and once payload_offset + data_len reaches payload_len the complete
 * NUL-terminated frame is delivered via cb(FP_WS_DATA). Note: NO event is raised for
 * WEBSOCKET_EVENT_ERROR / CLOSED, the session relies on DISCONNECTED + the WD_SESSION
 * watchdog for everything else.
 * Called by: esp_event loop of the websocket client (registered in fp_ws_create)
 * Calls: rx_reset, rx_append, fp_ws_event_cb (fp_task.c on_ws)
 */
static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)base;
    fp_ws_t *w = (fp_ws_t *)arg;
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;

    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "connected");
            w->cb(FP_WS_CONNECTED, NULL, 0, w->user);
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "disconnected");
            rx_reset(w);
            w->cb(FP_WS_DISCONNECTED, NULL, 0, w->user);
            break;
        case WEBSOCKET_EVENT_DATA:
            if (e->op_code == WS_TRANSPORT_OPCODES_CLOSE) break;   /* ignore close */
            if (e->op_code != WS_TRANSPORT_OPCODES_TEXT &&
                e->op_code != WS_TRANSPORT_OPCODES_CONT) break;    /* only text/cont */
            if (e->payload_offset == 0) rx_reset(w);
            if (e->data_len > 0) rx_append(w, e->data_ptr, e->data_len);
            if (e->payload_offset + e->data_len >= e->payload_len) {
                if (w->rx_len > 0)
                    w->cb(FP_WS_DATA, w->rx, w->rx_len, w->user);
                rx_reset(w);
            }
            break;
        default:
            break;
    }
}

/* fp_ws_create — allocate the wrapper and initialise the IDF websocket client.
 *
 * Builds the URI "<wss|ws>://host:port<path>?device_id=..." (wss only when a CA PEM is
 * configured), the "Authorization: Bearer" header, mutual-TLS client material and
 * the client options (10 s reconnect/network timeouts, 1 KB frame buffer, 8 KB task
 * stack because fp_session parsing/HMAC runs inside the DATA callback). uri/authz are
 * stack buffers — the IDF client copies them during init. Registers ws_event for all
 * events. Returns NULL on allocation or init failure. Does NOT connect yet.
 * Called by: fountain_proto_start (fp_task.c)
 * Calls: esp_websocket_client_init, esp_websocket_register_events
 * Related: fp_config_t (task_com.c task_com_start fills it), fp_ws_start
 */
fp_ws_t *fp_ws_create(const fp_config_t *cfg, fp_ws_event_cb cb, void *user) {
    fp_ws_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->cb = cb; w->user = user;

    /* Assemble the URI incl. device_id query. With CA -> wss:// (TLS, Trust
     * Anchor Pinning); without CA -> ws:// (plaintext, e.g. local test). */
    const char *scheme = cfg->ca_pem ? "wss" : "ws";
    char uri[256];
    snprintf(uri, sizeof uri, "%s://%s:%d%s?device_id=%s",
             scheme, cfg->server_host, cfg->server_port, cfg->server_path, cfg->device_id);
    char authz[256];
    snprintf(authz, sizeof authz, "Authorization: Bearer %s\r\n", cfg->bearer_token);

    esp_websocket_client_config_t wc = {0};
    wc.uri = uri;
    wc.cert_pem = cfg->ca_pem;        /* Trust Anchor Pinning */
    /* Mutual TLS: the device authenticates itself with its client
     * certificate; the server (ssl.CERT_REQUIRED) rejects anything else. */
    wc.client_cert = cfg->client_cert_pem;
    wc.client_key  = cfg->client_key_pem;
    wc.headers = authz;
    wc.subprotocol = "fountain";
    /* 10 s instead of 5 s: dampens reconnect storms on a lossy link (each
     * attempt is a full mTLS handshake worth of airtime). The IDF client
     * has no runtime setter for a true exponential backoff (config is
     * init-only) — deliberate deviation from Link_Robustness_v1 §B3; the
     * real storm brake is TLS session resumption + the 180-s WD grid. */
    wc.reconnect_timeout_ms = 10000;
    wc.network_timeout_ms = 10000;
    wc.buffer_size = 1024;
    /* The DATA callback runs in the WS client's task and does JSON parsing
     * + HMAC/SHA256 + canonicalization there — the default stack (~4 KB) is not enough
     * (stack overflow). Size it generously. */
    wc.task_stack = 8192;

    w->client = esp_websocket_client_init(&wc);
    if (!w->client) { free(w); return NULL; }
    esp_websocket_register_events(w->client, WEBSOCKET_EVENT_ANY, ws_event, w);
    return w;
}

/* fp_ws_start — start the client task (connect + automatic reconnects).
 *
 * Non-blocking; the connection result arrives asynchronously via ws_event.
 * Called by: fountain_proto_start (fp_task.c), after the TX queue/task exist
 * Related: fp_ws_restart (stop + start), fp_ws_destroy
 */
bool fp_ws_start(fp_ws_t *w) {
    return w && esp_websocket_client_start(w->client) == ESP_OK;
}

/* fp_ws_restart — stop and start the client again (watchdog stage-1 action).
 *
 * Hard restart of the WS client (connectivity watchdog): tears the client
 * task down and brings it up again. Recovers a client whose internal
 * reconnect machinery wedged (observed after an aborted TLS session).
 * esp_websocket_client_stop() joins the client task, so this blocks the caller
 * (the app_wd task) until the client task has exited — it must therefore never be
 * called from the client task itself. Drops a partial rx frame. The session object
 * is reset by the following DISCONNECTED/CONNECTED events in fp_task.c on_ws.
 * Called by: fountain_proto_recover (fp_task.c) <- wd_glue_session_recover
 *            (main/watchdog_table.c, WD_CH_SESSION)
 * Calls: rx_reset, esp_websocket_client_stop/start
 */
bool fp_ws_restart(fp_ws_t *w) {
    if (!w) return false;
    rx_reset(w);
    esp_websocket_client_stop(w->client);    /* joins the client task */
    return esp_websocket_client_start(w->client) == ESP_OK;
}

/* fp_ws_send — send one text frame, bounded wait.
 *
 * Returns false immediately when not connected (frame dropped, counted by the
 * caller as tx_fail), otherwise blocks up to 10 s in esp_websocket_client_send_text
 * and returns true only if the full length went out. Must be called from a task
 * other than the IDF client task (see the serialized TX path in fp_task.c).
 * Called by: tx_task_fn (fp_task.c) — the single sender
 * Related: s_tx_ok_count / s_tx_fail_count (fp_task.c), link_quality tx_fails
 */
bool fp_ws_send(fp_ws_t *w, const char *json) {
    if (!w || !esp_websocket_client_is_connected(w->client)) return false;
    int len = (int)strlen(json);
    /* Bounded timeout instead of portMAX_DELAY: if the TX path wedges, the
     * sender drops the frame and stays alive instead of hanging forever
     * (defense in depth on top of the serialized TX task in fp_task). */
    return esp_websocket_client_send_text(w->client, json, len,
                                          pdMS_TO_TICKS(10000)) == len;
}

/* fp_ws_destroy — stop the client, free the IDF handle and the wrapper.
 *
 * Currently unused in the firmware (the client lives for the whole uptime);
 * kept for API completeness / tests. NULL-safe.
 * Related: fp_ws_create
 */
void fp_ws_destroy(fp_ws_t *w) {
    if (!w) return;
    if (w->client) {
        esp_websocket_client_stop(w->client);
        esp_websocket_client_destroy(w->client);
    }
    free(w->rx);
    free(w);
}
