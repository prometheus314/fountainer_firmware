// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_server — lokaler WSS-Server, Transportschicht (firmware_server.md,
 * Umsetzungsplan AP4). Designregeln:
 *   - Der WS-Handler (httpd-Task) bleibt kurz (§22): Groessen-Check,
 *     Rate-Limit, Pool-Puffer, Deskriptor-Queue — nie blockieren (§23).
 *   - Nutzdaten liegen im festen Pool, Queues tragen nur Deskriptoren (§24).
 *   - Slots ueber Counting-Semaphore (§27); lru_purge ist AUS, damit httpd
 *     nicht am Semaphore vorbei aktive Sessions fuer neue Clients opfert.
 *   - Gesendet wird ausschliesslich ueber httpd_queue_work im httpd-Task
 *     (ein TX-Owner pro Socket, §41).
 *   - Ein Client-Fehler schliesst seine SESSION, nie das Geraet (§42).
 */
#include "local_server.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_https_server.h"
#include "esp_timer.h"

#include "debug.h"

#include "event_manager.h"
#include "local_buffer_pool.h"
#include "task_com.h"
#include "wlan_com.h"

static const char *TAG = "local_srv";

/* Contexts in this file:
 *   httpd task (prio 4): ws_handler, on_sess_free, tx_work (queued work items)
 *   local_worker task (prio 3): worker_task, timeout_scan, session_cleanup,
 *     and all local_protocol / task_com_apply_* / fp_session work
 *   event dispatch task: on_wlan_event -> server_start / server_stop
 *   any task: local_server_send (only mallocs + queues to httpd)
 * Data flow: socket -> ws_handler -> pool frame + local_desc_t in s_hRxq ->
 * worker_task -> local_protocol_on_frame -> fp_session -> local_send_adapter
 * -> local_server_session_send -> httpd_queue_work(tx_work) -> socket. */

/* ----- Zustaende --------------------------------------------------------- */
/* desc_kind_t — what a queued descriptor asks the worker to do. */
typedef enum { DESC_OPEN, DESC_FRAME, DESC_CLOSE } desc_kind_t;

/* local_desc_t — queue item (s_hRxq): slot + connection generation, and for
 * DESC_FRAME the pool buffer whose ownership passes to the worker. */
typedef struct {
    uint8_t        kind;          /* desc_kind_t */
    uint8_t        slot;
    uint32_t       conn_id;
    local_frame_t *frame;         /* nur DESC_FRAME */
} local_desc_t;

/* s_hd        httpd handle; NULL while the server is stopped (gates every send)
 * s_astSessions  one slot per allowed client (LOCAL_SERVER_MAX_CLIENTS)
 * s_hRxq      descriptor queue httpd -> worker (depth LOCAL_RX_QUEUE_DEPTH)
 * s_ulConnCtr connection generation counter -> local_session_t.connection_id */
static httpd_handle_t       s_hd;
static local_session_t      s_astSessions[LOCAL_SERVER_MAX_CLIENTS];
static SemaphoreHandle_t    s_hSlots;     /* Counting: freie Sessions       */
static SemaphoreHandle_t    s_hLock;      /* Session-Tabelle                */
static QueueHandle_t        s_hRxq;
static uint32_t             s_ulConnCtr;

#include "local_protocol.h"   /* Fountain-Verarbeitung (AP5) */

/* ----- TX: einziger Sendeweg (httpd-Task via queue_work) ----------------- */
/* tx_job_t — heap work item for httpd_queue_work: target socket + text frame
 * (flexible array member, allocated in local_server_send, freed in tx_work). */
typedef struct {
    int    sockfd;
    size_t len;
    char   data[];
} tx_job_t;

/* tx_work — httpd work item: send one WS text frame and free the job.
 *
 * Runs in the httpd task (the only TX owner per socket). Uses the async sender
 * because the synchronous httpd_ws_send_data() would re-queue a work item and
 * wait for it from inside the httpd task (deadlock). Send errors (socket gone
 * meanwhile) are only logged. Skips sending when the server is stopped.
 * Called by: httpd (queued by local_server_send)
 * Calls: httpd_ws_send_frame_async
 */
static void tx_work(void *arg)
{
    tx_job_t *job = arg;
    httpd_ws_frame_t f = {
        .final = true, .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)job->data, .len = job->len,
    };
    /* Wir laufen bereits im httpd-Task: nur der direkte Sender ist erlaubt.
     * httpd_ws_send_data() wuerde hier ein weiteres Work-Item queuen und
     * mit portMAX_DELAY darauf warten -> Deadlock des httpd-Tasks. */
    if (s_hd) {
        esp_err_t e = httpd_ws_send_frame_async(s_hd, job->sockfd, &f);
        if (e != ESP_OK)
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "ws send failed (fd %d): %s",
                    job->sockfd, esp_err_to_name(e));
    }
    free(job);
}

/* local_server_send — queue a text frame for a (slot, connection generation).
 *
 * Callable from any task. Drops silently (false) when the server is stopped,
 * the slot is inactive or conn_id no longer matches (stale descriptor after a
 * reconnect), or on malloc/queue failure. Copies the JSON into a tx_job_t.
 * Called by: local_server_session_send (-> local_protocol local_send_adapter)
 * Calls: httpd_queue_work(tx_work)
 * Related: local_session_t.connection_id (set in ws_handler)
 */
static bool local_server_send(uint8_t slot, uint32_t conn_id, const char *json)
{
    if (!s_hd || slot >= LOCAL_SERVER_MAX_CLIENTS) return false;
    local_session_t *s = &s_astSessions[slot];
    if (!s->active || s->connection_id != conn_id) return false;
    /* CLOSING: httpd already freed the socket context (on_sess_free) and may
     * reuse the fd before the worker's session_cleanup runs — never queue a
     * frame to it (fixed 2026-11-04). */
    if (s->state == LOCAL_SESSION_CLOSING) return false;

    const size_t len = strlen(json);
    tx_job_t *job = malloc(sizeof *job + len);
    if (!job) return false;
    job->sockfd = s->sockfd;
    job->len = len;
    memcpy(job->data, json, len);
    if (httpd_queue_work(s_hd, tx_work, job) != ESP_OK) {
        free(job);
        return false;
    }
    return true;
}

/* ----- Session-Verwaltung ------------------------------------------------ */
/* session_cleanup — release a slot after httpd closed its socket.
 *
 * Normally runs in the worker task (DESC_CLOSE); inline in the httpd task only
 * when the descriptor queue was full. Notifies local_protocol, wipes the
 * Fountain session (nonces/kid zeroised), frees the slot under s_hLock and
 * returns the counting-semaphore token so a new client can connect.
 * Called by: worker_task (DESC_CLOSE), on_sess_free (fallback)
 * Calls: local_protocol_on_close, fp_session_close
 * Related: ws_handler (slot allocation, the inverse)
 */
static void session_cleanup(uint8_t ucSlot)
{
    local_session_t *s = &s_astSessions[ucSlot];
    if (!s->active) return;
    local_protocol_on_close(s);
    fp_session_close(&s->protocol);      /* Nonces/Seq wischen (§28) */
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    s->active = false;
    s->state = LOCAL_SESSION_FREE;
    s->sockfd = -1;
    xSemaphoreGive(s_hLock);
    xSemaphoreGive(s_hSlots);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "session %u closed",
            (unsigned)ucSlot);
}

/* desc_enqueue — push a descriptor to the worker without ever blocking.
 *
 * httpd task context. On a full queue the frame (if any) is returned to the
 * pool, false is returned.
 * Called by: ws_handler (DESC_OPEN, DESC_FRAME), on_sess_free (DESC_CLOSE)
 * Calls: xQueueSend (timeout 0), local_buffer_release
 * Related: worker_task (consumer), LOCAL_RX_QUEUE_DEPTH
 */
static bool desc_enqueue(uint8_t kind, uint8_t slot, uint32_t conn_id,
                         local_frame_t *frame)
{
    local_desc_t d = { .kind = kind, .slot = slot,
                       .conn_id = conn_id, .frame = frame };
    if (xQueueSend(s_hRxq, &d, 0) != pdTRUE) {          /* NIE blockieren (§23) */
        if (frame) local_buffer_release(frame);
        return false;
    }
    return true;
}

/* on_sess_free — httpd free_ctx callback: the socket of a session is gone.
 *
 * httpd task context. Marks the session CLOSING (ws_handler/worker stop
 * processing it) and defers the actual release to the worker via DESC_CLOSE;
 * cleans up inline if the queue is full.
 * Called by: httpd (req->free_ctx set in ws_handler) on client close, error,
 *            httpd_sess_trigger_close (timeout_scan / local_server_session_close)
 *            and httpd_ssl_stop
 * Calls: desc_enqueue, session_cleanup
 */
/* httpd ruft das beim Socket-Ende (Client-Close, Fehler, Server-Stop). */
static void on_sess_free(void *ctx)
{
    local_session_t *s = ctx;
    if (!s || !s->active) return;
    s->state = LOCAL_SESSION_CLOSING;
    if (!desc_enqueue(DESC_CLOSE, (uint8_t)(s - s_astSessions),
                      s->connection_id, NULL))
        session_cleanup((uint8_t)(s - s_astSessions));   /* Queue voll: inline */
}

/* ----- WS-Handler (laeuft im httpd-Task — kurz halten!) ------------------ */
/* ws_drain — read and discard the payload of the frame announced in *pkt.
 *
 * The payload MUST be pulled out of the stream even when it is rejected —
 * otherwise the frame bytes stay unread, the next WS header is parsed from
 * the middle of them and the connection dies (found by fuzzing: a single
 * binary frame killed the session). httpd task only (single drain buffer:
 * RAM is the bottleneck, M1).
 * Called by: ws_handler (non-text frame, rate-limit drop, pool exhausted)
 */
static void ws_drain(httpd_req_t *req, httpd_ws_frame_t *pkt)
{
    static uint8_t s_aucDrain[LOCAL_MAX_FRAME_SIZE];
    if (pkt->len == 0) return;
    pkt->payload = s_aucDrain;
    httpd_ws_recv_frame(req, pkt, sizeof s_aucDrain);
}

/* ws_accept — post-handshake call: claim a slot token and a session struct.
 *
 * Takes the counting semaphore without waiting (full -> ESP_FAIL closes the
 * socket), claims the first free local_session_t under s_hLock with a fresh
 * connection generation, binds it as sess_ctx with on_sess_free and queues
 * DESC_OPEN so the worker sends the hello.
 * Called by: ws_handler (method == HTTP_GET)
 * Calls: desc_enqueue
 */
static esp_err_t ws_accept(httpd_req_t *req)
{
    if (xSemaphoreTake(s_hSlots, 0) != pdTRUE) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "connection rejected: no free slot");
        return ESP_FAIL;                                 /* schliesst Socket */
    }
    local_session_t *s = NULL;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    for (int i = 0; i < LOCAL_SERVER_MAX_CLIENTS; i++) {
        if (!s_astSessions[i].active) { s = &s_astSessions[i]; break; }
    }
    if (s) {
        memset(s, 0, offsetof(local_session_t, protocol));
        s->active = true;
        s->connection_id = ++s_ulConnCtr;
        s->sockfd = httpd_req_to_sockfd(req);
        s->state = LOCAL_SESSION_CONNECTED;
        s->last_activity_us = esp_timer_get_time();
        local_rate_limit_reset(&s->rate);
    }
    xSemaphoreGive(s_hLock);
    if (!s) { xSemaphoreGive(s_hSlots); return ESP_FAIL; }

    req->sess_ctx = s;
    req->free_ctx = on_sess_free;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "client connected (slot %u, fd %d)",
            (unsigned)(s - s_astSessions), s->sockfd);
    desc_enqueue(DESC_OPEN, (uint8_t)(s - s_astSessions),
                 s->connection_id, NULL);
    return ESP_OK;
}

/* ws_handler — httpd URI handler for /ws: slot allocation + frame intake.
 *
 * httpd task context, must stay short and never block.
 * 1. method == HTTP_GET (post-handshake call, IDF 5.5 behaviour): take a slot
 *    token (counting semaphore, 0 wait -> ESP_FAIL closes the socket), claim a
 *    free local_session_t under s_hLock, assign a new connection_id, bind it as
 *    sess_ctx with on_sess_free, and queue DESC_OPEN (worker sends hello).
 * 2. Data frame: reject (> LOCAL_MAX_FRAME_SIZE-1 -> close), drain non-text
 *    frames, apply the token-bucket rate limit (drop; 3 strikes/10 s -> close),
 *    copy the text into a pool buffer (overload -> drain), NUL-
 *    terminate and queue DESC_FRAME for the worker.
 * Returning ESP_FAIL makes httpd close the socket (-> on_sess_free).
 * Called by: httpd (s_stWsUri)
 * Calls: httpd_ws_recv_frame, local_rate_allow/violation_note,
 *        local_buffer_acquire/release, desc_enqueue
 * Related: s_hSlots, s_ulConnCtr, local_session_t
 */
static esp_err_t ws_handler(httpd_req_t *req)
{
    /* ACHTUNG IDF-Pin: In IDF 5.5.3 ruft httpd den Handler nach dem
     * WS-Handshake mit method==HTTP_GET auf (httpd_uri.c). IDF 6 tut das
     * NICHT mehr (return vor uri->handler; stattdessen
     * CONFIG_HTTPD_WS_POST_HANDSHAKE_CB_SUPPORT) — dieser Zweig wuerde dort
     * nie laufen: kein Slot, kein sess_ctx. Beim IDF-Upgrade anpassen! */
    if (req->method == HTTP_GET) return ws_accept(req);  /* Handshake fertig */

    local_session_t *s = req->sess_ctx;
    if (!s || !s->active || s->state == LOCAL_SESSION_CLOSING) return ESP_FAIL;
    const uint8_t ucSlot = (uint8_t)(s - s_astSessions);

    httpd_ws_frame_t pkt = { 0 };
    if (httpd_ws_recv_frame(req, &pkt, 0) != ESP_OK) return ESP_FAIL;

    /* Groessen-Limit VOR jeder Verarbeitung (§26); >= wegen NUL fuer cJSON. */
    if (pkt.len >= LOCAL_MAX_FRAME_SIZE) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "frame too large (%u) — forced close", (unsigned)pkt.len);
        return ESP_FAIL;
    }

    if (pkt.type != HTTPD_WS_TYPE_TEXT) {                 /* nur Text (§50) */
        /* Control-Frames (ping/pong/close) macht httpd selbst; hier landen
         * v. a. Daten-Frames vom Typ BINARY — leeren, nicht verarbeiten. */
        ws_drain(req, &pkt);
        return ESP_OK;
    }

    /* Rate-Limit: Drop ist billig, wiederholter Missbrauch schliesst (§33). */
    if (!local_rate_allow(&s->rate, 1.0f)) {
        const bool bClose = local_rate_violation_note(&s->rate);
        ws_drain(req, &pkt);
        if (bClose) {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "rate strikes exhausted — forced close (slot %u)", ucSlot);
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    local_frame_t *frame = local_buffer_acquire();
    if (!frame) {                                         /* Ueberlast (§25) */
        ws_drain(req, &pkt);
        return ESP_OK;
    }
    pkt.payload = frame->data;
    if (httpd_ws_recv_frame(req, &pkt, LOCAL_MAX_FRAME_SIZE) != ESP_OK) {
        local_buffer_release(frame);
        return ESP_FAIL;
    }
    frame->data[pkt.len] = '\0';
    frame->length = (uint16_t)pkt.len;
    s->last_activity_us = esp_timer_get_time();
    desc_enqueue(DESC_FRAME, ucSlot, s->connection_id, frame);
    return ESP_OK;
}

/* ----- Worker (EIN gemeinsamer Task fuer alle Slots, prio 3) ------------- */
/* timeout_scan — close sessions idle for more than LOCAL_IDLE_TIMEOUT_US (5 min).
 *
 * Worker task, runs on every 1-s queue timeout. Triggers the close through
 * httpd (httpd_sess_trigger_close -> on_sess_free -> DESC_CLOSE), it never
 * frees the slot itself.
 * Called by: worker_task
 * Calls: httpd_sess_trigger_close
 * Related: local_session_t.last_activity_us (refreshed in ws_handler)
 */
static void timeout_scan(void)
{
    const int64_t llNow = esp_timer_get_time();
    for (int i = 0; i < LOCAL_SERVER_MAX_CLIENTS; i++) {
        local_session_t *s = &s_astSessions[i];
        if (s->active && s->state != LOCAL_SESSION_CLOSING && s_hd &&
            llNow - s->last_activity_us > LOCAL_IDLE_TIMEOUT_US) {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "session %d idle timeout — closing", i);
            httpd_sess_trigger_close(s_hd, s->sockfd);   /* -> on_sess_free */
        }
    }
}

/* worker_task — "local_worker" FreeRTOS task (prio 3, 6 KiB): protocol driver.
 *
 * Drains s_hRxq: DESC_OPEN -> local_protocol_on_open (hello), DESC_FRAME ->
 * local_protocol_on_frame (fp_session dispatch incl. dp_write/command/log and
 * history pulls through task_com_apply_*), then returns the pool frame;
 * DESC_CLOSE -> session_cleanup. Descriptors whose slot is inactive or whose
 * conn_id is stale are skipped (frame still released). Every 1 s without a
 * descriptor it runs timeout_scan. All Fountain work for local sessions —
 * including NVS writes and reboots requested via dp_write — runs here.
 * Called by: FreeRTOS (created in local_server_init)
 * Calls: local_protocol_on_open/on_frame, session_cleanup, local_buffer_release,
 *        timeout_scan
 */
static void worker_task(void *arg)
{
    (void)arg;
    local_desc_t d;
    for (;;) {
        if (xQueueReceive(s_hRxq, &d, pdMS_TO_TICKS(1000)) != pdTRUE) {
            timeout_scan();                              /* 1-s-Tick (§43) */
            continue;
        }
        local_session_t *s = &s_astSessions[d.slot];
        const bool bStale = !s->active || s->connection_id != d.conn_id;

        switch ((desc_kind_t)d.kind) {
        case DESC_OPEN:
            if (!bStale) local_protocol_on_open(s);
            break;
        case DESC_FRAME:
            if (!bStale && s->state != LOCAL_SESSION_CLOSING)
                local_protocol_on_frame(s, (const char *)d.frame->data);
            local_buffer_release(d.frame);
            break;
        case DESC_CLOSE:
            if (!bStale) session_cleanup(d.slot);
            break;
        }
    }
}

/* ----- Start/Stop am WLAN-Lebenszyklus ----------------------------------- */
/* s_stWsUri — the single WebSocket endpoint (/ws, subprotocol "fountain"). */
static const httpd_uri_t s_stWsUri = {
    .uri = "/ws",
    .method = HTTP_GET,
    .handler = ws_handler,
    .is_websocket = true,
    .supported_subprotocol = "fountain",
};

/* server_start — bring up the mTLS WSS server on port 4443 (idempotent).
 *
 * Event dispatch task context (EVT_WLAN_CONNECTED) or main_init when WLAN is
 * already up. Refuses to start without CA + device cert + key (mTLS is
 * mandatory). Server cert = the device's combined client/server certificate;
 * client certs are verified against the embedded CA. httpd: >= 2 sockets,
 * LRU purge off (slots are policed by s_hSlots), prio 4, control port 32769.
 * Called by: on_wlan_event, local_server_init
 * Calls: task_com_tls_*_get, httpd_ssl_start, httpd_register_uri_handler
 * Related: server_stop, s_hd
 */
static void server_start(void)
{
    if (s_hd) return;
    const char *cert = task_com_tls_client_cert_get();   /* Kombi-Zert (AP1) */
    const char *key  = task_com_tls_client_key_get();
    const char *ca   = task_com_tls_ca_get();
    if (!cert || !key || !ca) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "no TLS material — local server stays OFF (mTLS mandatory)");
        return;
    }

    httpd_ssl_config_t cfg = HTTPD_SSL_CONFIG_DEFAULT();
    cfg.servercert     = (const uint8_t *)cert;
    cfg.servercert_len = strlen(cert) + 1;
    cfg.prvtkey_pem    = (const uint8_t *)key;
    cfg.prvtkey_len    = strlen(key) + 1;
    cfg.cacert_pem     = (const uint8_t *)ca;            /* => mTLS REQUIRED */
    cfg.cacert_len     = strlen(ca) + 1;
    cfg.port_secure    = LOCAL_SERVER_PORT;
    cfg.session_tickets = false;
    /* httpd-Socket-Kapazitaet ist NICHT die Session-Policy: die Zaehl-
     * Semaphore (s_hSlots) erzwingt LOCAL_SERVER_MAX_CLIENTS Fountain-Sessions.
     * httpd braucht aber MINDESTENS 2 Sockets, um zuverlaessig zu arbeiten
     * (mit max_open_sockets=1 nimmt esp_https_server nicht einmal die ERSTE
     * Verbindung sauber an). Der eine Extra-Socket erlaubt zudem, einen ueber
     * das Limit hinausgehenden Client per Semaphore SAUBER abzuweisen
     * (ESP_FAIL im GET-Handler) statt ihn auf TCP-Ebene haengen zu lassen. */
    cfg.httpd.max_open_sockets = LOCAL_SERVER_MAX_CLIENTS < 2
                                     ? 2 : LOCAL_SERVER_MAX_CLIENTS;
    cfg.httpd.lru_purge_enable = false;   /* Slots regelt das Semaphore (§27) */
    cfg.httpd.task_priority    = 4;       /* unter pump (6) und Cloud (5)     */
    cfg.httpd.core_id          = tskNO_AFFINITY;
    cfg.httpd.ctrl_port        = 32769;

    esp_err_t e = httpd_ssl_start(&s_hd, &cfg);
    if (e != ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "httpd_ssl_start: %s", esp_err_to_name(e));
        s_hd = NULL;
        return;
    }
    httpd_register_uri_handler(s_hd, &s_stWsUri);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "wss://0.0.0.0:%d/ws (mTLS, max %d clients)",
            LOCAL_SERVER_PORT, LOCAL_SERVER_MAX_CLIENTS);
}

/* server_stop — tear the server down (idempotent).
 *
 * Clears s_hd first so no further TX jobs are queued, then httpd_ssl_stop
 * closes every socket -> on_sess_free -> DESC_CLOSE -> slots are released by
 * the worker. Event dispatch task context (EVT_WLAN_DISCONNECTED).
 * Called by: on_wlan_event
 * Calls: httpd_ssl_stop
 */
static void server_stop(void)
{
    if (!s_hd) return;
    httpd_handle_t hd = s_hd;
    s_hd = NULL;                     /* keine neuen TX-Jobs mehr */
    httpd_ssl_stop(hd);              /* schliesst Sockets -> on_sess_free */
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "stopped");
}

/* on_wlan_event — bind the server lifecycle to the WLAN link.
 *
 * Called by: event bus (EVT_WLAN_CONNECTED / EVT_WLAN_DISCONNECTED, published
 *            by wlan_com event_handler)
 * Calls: server_start, server_stop
 */
static void on_wlan_event(system_event_t eEvent, const void *pvData, size_t szSize)
{
    (void)pvData; (void)szSize;
    if (eEvent == EVT_WLAN_CONNECTED)         server_start();
    else if (eEvent == EVT_WLAN_DISCONNECTED) server_stop();
}

/* ----- API --------------------------------------------------------------- */
/* local_server_init — one-time setup: lock, slot semaphore, queue, pool, worker.
 *
 * Subscribes to the WLAN events and starts the server at once if WLAN is
 * already connected. Returns ESP_ERR_NO_MEM / ESP_FAIL on allocation or task
 * creation failure (fatal INIT_STEP in main).
 * Called by: main_init (after task_com_start, before tm_start_all / wd_start)
 * Calls: local_buffer_pool_init, xTaskCreate(worker_task), event_manager_subscribe,
 *        wlan_com_connected_get, server_start
 */
esp_err_t local_server_init(void)
{
    s_hLock = xSemaphoreCreateMutex();
    s_hSlots = xSemaphoreCreateCounting(LOCAL_SERVER_MAX_CLIENTS,
                                        LOCAL_SERVER_MAX_CLIENTS);
    s_hRxq = xQueueCreate(LOCAL_RX_QUEUE_DEPTH, sizeof(local_desc_t));
    if (!s_hLock || !s_hSlots || !s_hRxq) return ESP_ERR_NO_MEM;
    local_buffer_pool_init();

    if (xTaskCreate(worker_task, "local_worker", 6144, NULL, 3,
                    NULL) != pdPASS)
        return ESP_FAIL;

    event_manager_subscribe(EVT_WLAN_CONNECTED, on_wlan_event);
    event_manager_subscribe(EVT_WLAN_DISCONNECTED, on_wlan_event);
    if (wlan_com_connected_get()) server_start();
    return ESP_OK;
}

/* local_server_session_send — send on behalf of a session struct.
 *
 * Derives slot index + connection generation from the session so a stale
 * pointer can never reach a successor connection in the same slot.
 * Called by: local_protocol local_send_adapter (fp_session transport)
 * Calls: local_server_send
 */
bool local_server_session_send(local_session_t *s, const char *json)
{
    return local_server_send((uint8_t)(s - s_astSessions),
                             s->connection_id, json);
}

/* local_server_session_close — force-close a session (protocol error etc.).
 *
 * Asks httpd to close the socket; the slot is released later through
 * on_sess_free -> DESC_CLOSE -> session_cleanup. No-op when already closing
 * or when the server is stopped.
 * Called by: local_protocol_on_open (hello send failed),
 *            local_protocol_on_frame (JSON strike budget exhausted)
 * Calls: httpd_sess_trigger_close
 */
void local_server_session_close(local_session_t *s)
{
    if (!s_hd || !s->active || s->state == LOCAL_SESSION_CLOSING) return;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "session %u forced close (protocol error)",
            (unsigned)(s - s_astSessions));
    httpd_sess_trigger_close(s_hd, s->sockfd);           /* -> on_sess_free */
}
