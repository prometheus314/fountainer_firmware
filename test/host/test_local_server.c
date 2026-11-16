// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/local_server/local_server.c — the transport of the
 * local maintenance server (mTLS WebSocket on port 4443), together with the
 * real frame pool and rate limiter. esp_https_server, the queue, the
 * semaphores and the worker task are mocks (mocks_network): the test calls
 * the registered URI handler like httpd would, runs the worker body until its
 * queue is empty and plays the socket close callbacks.
 *
 * The protocol layer (local_protocol_on_open/_frame/_close) is a recorder.
 *
 * Built for several LOCAL_SERVER_MAX_CLIENTS values (run_network.sh): 1 is
 * the shipped configuration; 5 additionally reaches the descriptor-queue
 * overflow paths, which cannot occur with fewer than 4 slots (each slot
 * queues at most OPEN + CLOSE, the pool at most 2 frames, the queue holds 8).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tcheck.h"
#include "local_buffer_pool.h"
#include "local_protocol.h"
#include "local_server.h"
#include "mock_net.h"
#include "stubs_common.h"

#define MAXC LOCAL_SERVER_MAX_CLIENTS

/* ---- test doubles ------------------------------------------------------------ */

int64_t fp_now_ms(void) { return 0; }

static const char *s_pstrCert = "CERT-PEM", *s_pstrKey = "KEY-PEM", *s_pstrCa = "CA-PEM";
const char *task_com_tls_client_cert_get(void) { return s_pstrCert; }
const char *task_com_tls_client_key_get(void)  { return s_pstrKey; }
const char *task_com_tls_ca_get(void)          { return s_pstrCa; }

static bool s_bWlanUp;
bool wlan_com_connected_get(void) { return s_bWlanUp; }

static struct {
    int  open_calls, frame_calls, close_calls;
    local_session_t *last;
    uint32_t open_conn_id; int open_fd; local_session_state_t open_state; bool open_active;
    char frame[LOCAL_MAX_FRAME_SIZE + 16];
    const char *reply;              /* sent from inside the frame hook when set */
    bool reply_ok;
    bool close_from_frame;          /* frame hook asks for a forced close       */
    local_session_state_t close_state;
} s_stProto;

void local_protocol_on_open(local_session_t *s)
{
    s_stProto.open_calls++;
    s_stProto.last = s;
    s_stProto.open_conn_id = s->connection_id;
    s_stProto.open_fd = s->sockfd;
    s_stProto.open_state = s->state;
    s_stProto.open_active = s->active;
}
void local_protocol_on_frame(local_session_t *s, const char *json)
{
    s_stProto.frame_calls++;
    s_stProto.last = s;
    snprintf(s_stProto.frame, sizeof s_stProto.frame, "%s", json);
    if (s_stProto.reply) s_stProto.reply_ok = local_server_session_send(s, s_stProto.reply);
    if (s_stProto.close_from_frame) local_server_session_close(s);
}
void local_protocol_on_close(local_session_t *s)
{
    s_stProto.close_calls++;
    s_stProto.last = s;
    s_stProto.close_state = s->state;
}

/* ---- httpd stand-in ------------------------------------------------------------ */

typedef esp_err_t (*uri_handler_t)(httpd_req_t *);
static uri_handler_t s_pfnHandler;

/* Post-handshake call of the URI handler for a new socket. */
static esp_err_t c_connect(httpd_req_t *r, int fd)
{
    memset(r, 0, sizeof *r);
    r->method = HTTP_GET;
    r->mock_sockfd = fd;
    return s_pfnHandler(r);
}
/* One inbound WebSocket frame on an established socket. */
static esp_err_t c_frame(httpd_req_t *r, httpd_ws_type_t type, const void *data, size_t len)
{
    r->method = 0;
    g_mn.ws_in_type = type;
    g_mn.ws_in_data = data;
    g_mn.ws_in_len = len;
    return s_pfnHandler(r);
}
static esp_err_t c_text(httpd_req_t *r, const char *text)
{
    return c_frame(r, HTTPD_WS_TYPE_TEXT, text, strlen(text));
}
/* httpd closes the socket: the session context is freed exactly once. */
static void c_drop(httpd_req_t *r)
{
    if (r->free_ctx && r->sess_ctx) r->free_ctx(r->sess_ctx);
    r->sess_ctx = NULL;
}
/* Let the worker task drain its queue, then `idle` one-second ticks. */
static void worker(int idle)
{
    g_mn.queue_idle_budget = idle;
    mock_task_run(0);
}
static local_session_t *sess(httpd_req_t *r) { return r->sess_ctx; }

/* Frames currently free in the pool (acquire all, release again). */
static int pool_free(void)
{
    local_frame_t *ap[LOCAL_FRAME_POOL_COUNT];
    int n = 0;
    while (n < LOCAL_FRAME_POOL_COUNT && (ap[n] = local_buffer_acquire()) != NULL) n++;
    for (int i = 0; i < n; i++) local_buffer_release(ap[i]);
    return n;
}

/* ---- tests ------------------------------------------------------------------------ */

static void test_init_and_start(void)
{
    s_bWlanUp = false;
    TCHECK(local_server_init() == ESP_OK, "init succeeds");
    TCHECK(g_mn.task_n == 1 && !strcmp(g_mn.tasks[0].name, "local_worker") && g_mn.tasks[0].prio == 3,
           "init: worker task 'local_worker' at priority 3");
    TCHECK(g_stub.subs_n == 2, "init: subscribed to the two WLAN events");
    TCHECK(g_mn.ssl_start_calls == 0, "init without WLAN: server not started");
    TCHECK(pool_free() == LOCAL_FRAME_POOL_COUNT, "init: frame pool ready");

    /* mTLS is mandatory: any missing PEM keeps the server off. */
    const char **appstr[] = { &s_pstrCert, &s_pstrKey, &s_pstrCa };
    for (int i = 0; i < 3; i++) {
        const char *pstrSaved = *appstr[i];
        *appstr[i] = NULL;
        stub_deliver(EVT_WLAN_CONNECTED, NULL, 0);
        TCHECK(g_mn.ssl_start_calls == 0 && strstr(g_stub.log_last, "stays OFF") != NULL,
               "missing TLS material #%d: server stays off", i);
        *appstr[i] = pstrSaved;
    }

    /* httpd refuses to start: retried on the next WLAN connect. */
    g_mn.ssl_start_ret = ESP_FAIL;
    stub_deliver(EVT_WLAN_CONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_start_calls == 1 && g_mn.uri == NULL, "start failure: no handler registered");
    g_mn.ssl_start_ret = ESP_OK;

    stub_deliver(EVT_WLAN_CONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_start_calls == 2 && g_mn.uri != NULL, "WLAN up + TLS material: server started");
    const httpd_ssl_config_t *c = &g_mn.ssl_cfg;
    TCHECK(c->port_secure == LOCAL_SERVER_PORT && LOCAL_SERVER_PORT == 4443, "listens on 4443");
    TCHECK(c->cacert_pem == (const uint8_t *)s_pstrCa && c->cacert_len == strlen(s_pstrCa) + 1,
           "client certificates are verified against the CA (mTLS), length incl. NUL");
    TCHECK(c->servercert == (const uint8_t *)s_pstrCert && c->servercert_len == strlen(s_pstrCert) + 1 &&
           c->prvtkey_pem == (const uint8_t *)s_pstrKey && c->prvtkey_len == strlen(s_pstrKey) + 1,
           "server certificate/key = device certificate/key");
    TCHECK(!c->session_tickets, "TLS session tickets off");
    TCHECK(!c->httpd.lru_purge_enable, "LRU purge off (slots are policed by the semaphore)");
    TCHECK(c->httpd.max_open_sockets >= 2 && c->httpd.max_open_sockets >= MAXC,
           "httpd sockets: at least 2 and at least one per slot (%u)", (unsigned)c->httpd.max_open_sockets);
    TCHECK(c->httpd.task_priority == 4, "httpd task priority 4 (below pump and cloud)");
    TCHECK(!strcmp(g_mn.uri->uri, "/ws") && g_mn.uri->is_websocket && g_mn.uri->method == HTTP_GET &&
           !strcmp(g_mn.uri->supported_subprotocol, "fountain"),
           "endpoint /ws, WebSocket, subprotocol 'fountain'");
    s_pfnHandler = g_mn.uri->handler;

    stub_deliver(EVT_WLAN_CONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_start_calls == 2, "second WLAN-connected event: start is idempotent");
}

static void test_accept_and_slots(void)
{
    httpd_req_t ar[MAXC + 1];
    uint32_t ulPrevId = 0;
    for (int i = 0; i < MAXC; i++) {
        TCHECK(c_connect(&ar[i], 60 + i) == ESP_OK, "client %d accepted", i);
        TCHECK(sess(&ar[i]) != NULL && ar[i].free_ctx != NULL, "client %d: session context + free callback bound", i);
        TCHECK(sess(&ar[i])->active && sess(&ar[i])->state == LOCAL_SESSION_CONNECTED &&
               sess(&ar[i])->sockfd == 60 + i, "client %d: slot active, CONNECTED, fd stored", i);
        TCHECK(sess(&ar[i])->connection_id > ulPrevId, "client %d: new connection generation", i);
        TCHECK(sess(&ar[i])->rate.tokens == LOCAL_RATE_CAPACITY, "client %d: rate limiter reset", i);
        ulPrevId = sess(&ar[i])->connection_id;
        for (int k = 0; k < i; k++)
            TCHECK(sess(&ar[k]) != sess(&ar[i]), "client %d uses another slot than client %d", i, k);
    }
    TCHECK(s_stProto.open_calls == 0, "accept does no protocol work in the httpd task");

    /* One client too many: refused cleanly, nobody is evicted. */
    TCHECK(c_connect(&ar[MAXC], 99) == ESP_FAIL, "client beyond the limit refused");
    TCHECK(ar[MAXC].sess_ctx == NULL && ar[MAXC].free_ctx == NULL, "refused client gets no session context");
    TCHECK(strstr(g_stub.log_last, "no free slot") != NULL, "refusal is logged");
    for (int i = 0; i < MAXC; i++)
        TCHECK(sess(&ar[i])->active && sess(&ar[i])->state == LOCAL_SESSION_CONNECTED,
               "existing client %d untouched by the refusal", i);

    worker(0);
    TCHECK(s_stProto.open_calls == MAXC, "worker opens every accepted session (sends hello)");
    TCHECK(s_stProto.open_active && s_stProto.open_state == LOCAL_SESSION_CONNECTED &&
           s_stProto.open_fd == 60 + MAXC - 1 && s_stProto.open_conn_id == ulPrevId,
           "open hook sees the claimed slot");

    /* Close everything again; slots become available only after the worker ran. */
    for (int i = 0; i < MAXC; i++) {
        local_session_t *s = sess(&ar[i]);
        c_drop(&ar[i]);
        TCHECK(s->state == LOCAL_SESSION_CLOSING && s->active, "client %d dropped: CLOSING until the worker ran", i);
    }
    httpd_req_t stLate;
    TCHECK(c_connect(&stLate, 98) == ESP_FAIL, "no slot is reused before its cleanup ran");
    worker(0);
    TCHECK(s_stProto.close_calls == MAXC && s_stProto.close_state == LOCAL_SESSION_CLOSING,
           "worker notifies the protocol layer for every closed session");
    TCHECK(c_connect(&stLate, 98) == ESP_OK && sess(&stLate)->connection_id > ulPrevId,
           "freed slot accepts a new client with a newer generation");
    TCHECK(sess(&stLate)->json_strikes == 0 && sess(&stLate)->state == LOCAL_SESSION_CONNECTED,
           "reused slot starts clean");
    c_drop(&stLate);
    worker(0);
}

static void test_frames(void)
{
    httpd_req_t r;
    memset(&s_stProto, 0, sizeof s_stProto);
    c_connect(&r, 70);
    worker(0);

    g_mock_time_us += 5000000;
    int reads = g_mn.ws_payload_reads;
    TCHECK(c_text(&r, "{\"type\":\"dp_read\"}") == ESP_OK, "text frame accepted");
    TCHECK(g_mn.ws_payload_reads == reads + 1 && g_mn.ws_payload_max_len == LOCAL_MAX_FRAME_SIZE,
           "payload read into a pool frame");
    TCHECK(sess(&r)->last_activity_us == g_mock_time_us, "text frame refreshes the idle timer");
    TCHECK(s_stProto.frame_calls == 0 && pool_free() == LOCAL_FRAME_POOL_COUNT - 1,
           "frame waits in the pool for the worker");
    worker(0);
    TCHECK(s_stProto.frame_calls == 1 && !strcmp(s_stProto.frame, "{\"type\":\"dp_read\"}") &&
           s_stProto.last == sess(&r), "worker hands the NUL-terminated text to the protocol layer");
    TCHECK(pool_free() == LOCAL_FRAME_POOL_COUNT, "pool frame released after processing");

    /* A previous, longer frame must not leak into a shorter one (termination). */
    c_text(&r, "{\"a\":\"0123456789012345678901234567890123456789\"}");
    worker(0);
    c_text(&r, "{}");
    worker(0);
    TCHECK(!strcmp(s_stProto.frame, "{}"), "short frame after a long one: terminated at its own length");

    /* Empty text frame: delivered as an empty string. */
    c_frame(&r, HTTPD_WS_TYPE_TEXT, "", 0);
    worker(0);
    TCHECK(s_stProto.frame_calls == 4 && s_stProto.frame[0] == '\0', "empty text frame delivered as \"\"");

    /* Size limit: LOCAL_MAX_FRAME_SIZE-1 bytes fit (NUL needs the last byte). */
    static char s_acBig[LOCAL_MAX_FRAME_SIZE + 8];
    memset(s_acBig, 'x', sizeof s_acBig);
    sess(&r)->rate.tokens = LOCAL_RATE_CAPACITY;
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_TEXT, s_acBig, LOCAL_MAX_FRAME_SIZE - 1) == ESP_OK, "2047-byte frame accepted");
    worker(0);
    TCHECK(strlen(s_stProto.frame) == LOCAL_MAX_FRAME_SIZE - 1, "2047-byte frame delivered complete and terminated");

    int calls = s_stProto.frame_calls;
    reads = g_mn.ws_payload_reads;
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_TEXT, s_acBig, LOCAL_MAX_FRAME_SIZE) == ESP_FAIL,
           "2048-byte frame: forced close (handler fails)");
    TCHECK(g_mn.ws_payload_reads == reads && pool_free() == LOCAL_FRAME_POOL_COUNT,
           "oversized frame: nothing read, no pool frame used");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_TEXT, s_acBig, 65536 + 10) == ESP_FAIL,
           "length that would wrap the 16-bit frame length: refused");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_BINARY, s_acBig, 1u << 20) == ESP_FAIL, "1 MiB binary frame: refused");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_TEXT, s_acBig, (size_t)-1) == ESP_FAIL, "length SIZE_MAX: refused");
    worker(0);
    TCHECK(s_stProto.frame_calls == calls, "nothing of the oversized frames reached the protocol layer");

    /* Non-text frames: payload drained (the stream stays in sync), not processed. */
    reads = g_mn.ws_payload_reads;
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_BINARY, s_acBig, 300) == ESP_OK, "binary frame tolerated");
    TCHECK(g_mn.ws_payload_reads == reads + 1 && g_mn.ws_payload_max_len >= 300, "binary payload drained");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_BINARY, s_acBig, LOCAL_MAX_FRAME_SIZE - 1) == ESP_OK &&
           g_mn.ws_payload_reads == reads + 2, "largest binary frame drained completely");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_CONTINUE, s_acBig, 10) == ESP_OK &&
           g_mn.ws_payload_reads == reads + 3, "continuation frame drained");
    TCHECK(c_frame(&r, HTTPD_WS_TYPE_BINARY, NULL, 0) == ESP_OK && g_mn.ws_payload_reads == reads + 3,
           "empty binary frame: nothing to drain");
    worker(0);
    TCHECK(s_stProto.frame_calls == calls && pool_free() == LOCAL_FRAME_POOL_COUNT,
           "non-text frames never reach the protocol layer or the pool");

    /* Receive errors. */
    g_mn.ws_hdr_ret = ESP_FAIL;
    TCHECK(c_text(&r, "{}") == ESP_FAIL, "frame header cannot be read: handler fails");
    g_mn.ws_hdr_ret = ESP_OK;
    g_mn.ws_payload_ret = ESP_FAIL;
    TCHECK(c_text(&r, "{}") == ESP_FAIL, "payload cannot be read: handler fails");
    TCHECK(pool_free() == LOCAL_FRAME_POOL_COUNT, "failed payload read returns the pool frame");
    g_mn.ws_payload_ret = ESP_OK;
    worker(0);
    TCHECK(s_stProto.frame_calls == calls, "failed receives deliver nothing");

    /* Request without a session context (socket never passed the accept). */
    httpd_req_t stNoCtx;
    memset(&stNoCtx, 0, sizeof stNoCtx);
    TCHECK(c_text(&stNoCtx, "{}") == ESP_FAIL, "data frame without session context refused");

    c_drop(&r);
    worker(0);
}

static void test_overload(void)
{
    httpd_req_t r;
    memset(&s_stProto, 0, sizeof s_stProto);
    c_connect(&r, 71);
    worker(0);

    /* Pool exhaustion: the worker is busy, frames pile up. */
    for (int i = 0; i < LOCAL_FRAME_POOL_COUNT; i++)
        TCHECK(c_text(&r, "{\"n\":1}") == ESP_OK, "frame %d queued while the worker is busy", i);
    int reads = g_mn.ws_payload_reads;
    TCHECK(c_text(&r, "{\"n\":\"lost\"}") == ESP_OK, "pool exhausted: frame dropped, connection kept");
    TCHECK(g_mn.ws_payload_reads == reads + 1, "dropped frame was drained from the socket");
    worker(0);
    TCHECK(s_stProto.frame_calls == LOCAL_FRAME_POOL_COUNT && strstr(s_stProto.frame, "lost") == NULL,
           "only the pooled frames are processed");
    TCHECK(c_text(&r, "{\"n\":2}") == ESP_OK && pool_free() == LOCAL_FRAME_POOL_COUNT - 1,
           "after the worker caught up frames flow again");
    worker(0);

    /* Rate limit: burst of 20, then drops; the third drop closes. */
    sess(&r)->rate.tokens = LOCAL_RATE_CAPACITY;
    sess(&r)->rate.last_refill_us = g_mock_time_us;
    int calls = s_stProto.frame_calls;
    for (int i = 0; i < 20; i++) {
        c_text(&r, "{}");
        worker(0);
    }
    TCHECK(s_stProto.frame_calls == calls + 20, "burst of 20 frames processed");
    reads = g_mn.ws_payload_reads;
    TCHECK(c_text(&r, "{\"drop\":1}") == ESP_OK, "frame 21: dropped, connection kept");
    TCHECK(c_text(&r, "{\"drop\":2}") == ESP_OK, "frame 22: dropped, connection kept");
    TCHECK(g_mn.ws_payload_reads == reads + 2, "rate-limited frames are drained from the socket");
    int64_t llAct = sess(&r)->last_activity_us;
    g_mock_time_us += 1000;
    TCHECK(c_text(&r, "{\"drop\":3}") == ESP_FAIL, "third dropped frame within 10 s: forced close");
    TCHECK(g_mn.ws_payload_reads == reads + 3, "even the closing frame is drained");
    TCHECK(sess(&r)->last_activity_us == llAct, "dropped frames do not refresh the idle timer");
    worker(0);
    TCHECK(s_stProto.frame_calls == calls + 20 && pool_free() == LOCAL_FRAME_POOL_COUNT,
           "dropped frames reach neither pool nor protocol layer");

    /* Binary frames are not rate limited (they cost no processing). */
    c_drop(&r);
    worker(0);
    c_connect(&r, 71);
    worker(0);
    bool bOk = true;
    for (int i = 0; i < 200; i++)
        if (c_frame(&r, HTTPD_WS_TYPE_BINARY, "abc", 3) != ESP_OK) bOk = false;
    TCHECK(bOk && sess(&r)->rate.tokens == LOCAL_RATE_CAPACITY, "200 binary frames: drained, bucket untouched");
    c_drop(&r);
    worker(0);
}

static void test_close_paths(void)
{
    httpd_req_t r;
    memset(&s_stProto, 0, sizeof s_stProto);
    c_connect(&r, 72);
    worker(0);
    local_session_t *s = sess(&r);

    /* Frame queued, then the socket dies before the worker ran. */
    c_text(&r, "{\"late\":true}");
    r.free_ctx(s);                               /* httpd: socket closed */
    TCHECK(s->state == LOCAL_SESSION_CLOSING, "socket close marks the session CLOSING");
    TCHECK(c_text(&r, "{}") == ESP_FAIL, "no frames are accepted for a CLOSING session");
    TCHECK(!local_server_session_send(s, "{\"x\":1}") && g_mn.work_n == 0,
           "nothing is sent to a CLOSING session (fd may already be reused)");
    int closes = g_mn.trigger_close_calls;
    local_server_session_close(s);
    TCHECK(g_mn.trigger_close_calls == closes, "forced close of a CLOSING session is a no-op");
    worker(0);
    TCHECK(s_stProto.frame_calls == 0, "frame of a dead connection is not processed");
    TCHECK(s_stProto.close_calls == 1 && !s->active && s->state == LOCAL_SESSION_FREE && s->sockfd == -1,
           "worker released the slot");
    TCHECK(pool_free() == LOCAL_FRAME_POOL_COUNT, "frame of the dead connection went back to the pool");

    /* The free callback tolerates NULL and an already released slot. */
    r.free_ctx(NULL);
    r.free_ctx(s);
    worker(0);
    TCHECK(s_stProto.close_calls == 1, "late/duplicate free callbacks do not release twice");
    r.sess_ctx = NULL;

    /* Slot accounting: every slot can be claimed again (no token lost or duplicated). */
    httpd_req_t ar[MAXC + 1];
    int n = 0;
    for (int i = 0; i <= MAXC; i++) if (c_connect(&ar[i], 80 + i) == ESP_OK) n++;
    TCHECK(n == MAXC, "after close/duplicate-free exactly %d slots are available", MAXC);
    for (int i = 0; i < MAXC; i++) c_drop(&ar[i]);
    worker(0);

    /* Forced close requested by the protocol layer goes through httpd. */
    memset(&s_stProto, 0, sizeof s_stProto);
    c_connect(&r, 73);
    worker(0);
    s_stProto.close_from_frame = true;
    closes = g_mn.trigger_close_calls;
    c_text(&r, "garbage");
    worker(0);
    TCHECK(g_mn.trigger_close_calls == closes + 1 && g_mn.trigger_close_fd == 73,
           "protocol error: httpd is asked to close exactly this socket");
    TCHECK(sess(&r)->active && sess(&r)->state != LOCAL_SESSION_FREE,
           "the slot is only released once httpd confirmed the close");
    s_stProto.close_from_frame = false;
    c_drop(&r);
    worker(0);
    TCHECK(s_stProto.close_calls == 1, "confirmed close released the slot");
}

static void test_tx(void)
{
    httpd_req_t r;
    memset(&s_stProto, 0, sizeof s_stProto);
    c_connect(&r, 74);
    worker(0);

    /* Reply produced by the protocol layer inside the worker. */
    s_stProto.reply = "{\"type\":\"dp_report\",\"dp\":{}}";
    int sends = g_mn.ws_send_calls;
    c_text(&r, "{\"type\":\"dp_read\"}");
    worker(0);
    TCHECK(s_stProto.reply_ok && g_mn.work_n == 1 && g_mn.ws_send_calls == sends,
           "reply is queued to the httpd task, not sent from the worker");
    mock_httpd_run_work();
    TCHECK(g_mn.ws_send_calls == sends + 1 && g_mn.ws_send_fd == 74, "httpd task sends to the session's socket");
    TCHECK(g_mn.ws_sent_len == strlen(s_stProto.reply) && !strcmp(g_mn.ws_sent, s_stProto.reply),
           "frame carries exactly the JSON text (no terminator)");
    s_stProto.reply = NULL;

    /* Large reply (log batch size). */
    static char s_acBig[12000];
    memset(s_acBig, 'r', sizeof s_acBig - 1);
    TCHECK(local_server_session_send(sess(&r), s_acBig), "12 kB reply queued");
    mock_httpd_run_work();
    TCHECK(g_mn.ws_sent_len == sizeof s_acBig - 1 && g_mn.ws_sent[sizeof s_acBig - 2] == 'r',
           "12 kB reply sent complete");
    TCHECK(local_server_session_send(sess(&r), ""), "empty frame queued");
    mock_httpd_run_work();
    TCHECK(g_mn.ws_sent_len == 0, "empty frame sent with length 0");

    /* httpd cannot take the work item. */
    g_mn.queue_work_ret = ESP_FAIL;
    TCHECK(!local_server_session_send(sess(&r), "{}") && g_mn.work_n == 0, "work queue full: send reports failure");
    g_mn.queue_work_ret = ESP_OK;

    /* A send error (peer gone) is logged; the session is torn down by httpd. */
    g_mn.ws_send_ret = ESP_FAIL;
    local_server_session_send(sess(&r), "{}");
    mock_httpd_run_work();
    TCHECK(strstr(g_stub.log_last, "ws send failed") != NULL && sess(&r)->active, "send error only logged");
    g_mn.ws_send_ret = ESP_OK;

    /* Server stops while a reply is still queued: dropped, not sent. */
    local_server_session_send(sess(&r), "{\"queued\":1}");
    sends = g_mn.ws_send_calls;
    stub_deliver(EVT_WLAN_DISCONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_stop_calls == 1, "WLAN lost: server stopped");
    mock_httpd_run_work();
    TCHECK(g_mn.ws_send_calls == sends, "reply queued before the stop is not sent on a dead server");
    TCHECK(!local_server_session_send(sess(&r), "{}"), "no sends while the server is stopped");
    int closes = g_mn.trigger_close_calls;
    local_server_session_close(sess(&r));
    TCHECK(g_mn.trigger_close_calls == closes, "forced close while stopped is a no-op");

    /* httpd_ssl_stop closed the socket: cleanup still works with the server down. */
    c_drop(&r);
    worker(3);
    TCHECK(s_stProto.close_calls == 1 && g_mn.trigger_close_calls == closes,
           "slot released after the stop; idle scan does not touch a stopped server");
    stub_deliver(EVT_WLAN_DISCONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_stop_calls == 1, "second WLAN-lost event: stop is idempotent");

    int starts = g_mn.ssl_start_calls;
    stub_deliver(EVT_WLAN_CONNECTED, NULL, 0);
    TCHECK(g_mn.ssl_start_calls == starts + 1, "WLAN back: server restarted");
    TCHECK(c_connect(&r, 75) == ESP_OK, "clients are accepted again after the restart");
    c_drop(&r);
    worker(0);
}

static void test_idle_timeout(void)
{
    httpd_req_t r;
    c_connect(&r, 76);
    worker(0);
    int closes = g_mn.trigger_close_calls;

    g_mock_time_us += LOCAL_IDLE_TIMEOUT_US;      /* exactly 5 min: not yet */
    worker(1);
    TCHECK(g_mn.trigger_close_calls == closes, "idle for exactly 5 min: still open");
    g_mock_time_us += 1;
    worker(1);
    TCHECK(g_mn.trigger_close_calls == closes + 1 && g_mn.trigger_close_fd == 76,
           "idle for more than 5 min: httpd asked to close the socket");
    TCHECK(sess(&r)->active, "the idle scan itself never frees the slot");
    c_drop(&r);                                   /* httpd confirms */
    worker(2);
    TCHECK(g_mn.trigger_close_calls == closes + 1, "a CLOSING / free slot is not triggered again");

    /* Activity keeps the session alive. */
    c_connect(&r, 77);
    worker(0);
    closes = g_mn.trigger_close_calls;
    for (int i = 0; i < 4; i++) {
        g_mock_time_us += LOCAL_IDLE_TIMEOUT_US - 1000000;
        c_text(&r, "{}");
        worker(1);
    }
    TCHECK(g_mn.trigger_close_calls == closes, "a frame every 299 s keeps the session open for 20 min");

    /* Only text frames count as activity. */
    g_mock_time_us += LOCAL_IDLE_TIMEOUT_US - 1000000;
    c_frame(&r, HTTPD_WS_TYPE_BINARY, "x", 1);
    g_mock_time_us += 2000000;
    worker(1);
    TCHECK(g_mn.trigger_close_calls == closes + 1, "binary frames do not postpone the idle timeout");
    c_drop(&r);
    worker(0);
}

#if LOCAL_SERVER_MAX_CLIENTS >= 4
/* Descriptor queue overflow (needs >= 4 slots): closes are then completed
 * inline in the httpd task, and descriptors that were queued for the old
 * connection of a reused slot must be recognised as stale. */
static void test_queue_overflow(void)
{
    httpd_req_t ar[MAXC], stNew;
    memset(&s_stProto, 0, sizeof s_stProto);
    for (int i = 0; i < MAXC; i++) c_connect(&ar[i], 100 + i);          /* MAXC x OPEN */
    c_text(&ar[0], "{\"from\":\"old connection\"}");                     /* + FRAME      */
    local_session_t *s0 = sess(&ar[0]);
    uint32_t ulOldId = s0->connection_id;
    /* Fill the queue with CLOSE descriptors of the other clients. */
    int i = MAXC - 1;
    for (; i > 0; i--) c_drop(&ar[i]);
    /* Queue is full now: this close is completed inline. */
    c_drop(&ar[0]);
    TCHECK(!s0->active && s0->state == LOCAL_SESSION_FREE, "queue full: close completed inline, slot free");
    TCHECK(s_stProto.close_calls >= 1, "inline close still notifies the protocol layer");

    /* The freed slot is taken by a new client while descriptors of the old
     * connection (OPEN, FRAME) are still queued. */
    TCHECK(c_connect(&stNew, 150) == ESP_OK && sess(&stNew) == s0 && s0->connection_id != ulOldId,
           "slot reused by a new connection");
    int opens = s_stProto.open_calls;
    worker(0);
    TCHECK(s_stProto.frame_calls == 0, "frame of the old connection is not delivered to the new one");
    TCHECK(s0->active && s0->state == LOCAL_SESSION_CONNECTED && s0->sockfd == 150,
           "stale descriptors did not disturb the new session");
    TCHECK(pool_free() == LOCAL_FRAME_POOL_COUNT, "stale frame returned to the pool");
    TCHECK(s_stProto.open_calls - opens <= MAXC, "no open for a stale generation");

    c_drop(&stNew);
    worker(0);
    int n = 0;
    for (i = 0; i < MAXC; i++) if (c_connect(&ar[i], 100 + i) == ESP_OK) n++;
    TCHECK(n == MAXC && c_connect(&stNew, 151) == ESP_FAIL, "slot accounting intact after the overflow");
    for (i = 0; i < MAXC; i++) c_drop(&ar[i]);
    worker(0);
}
#endif

int main(void)
{
    stub_reset();
    mock_net_reset();
    test_init_and_start();
    test_accept_and_slots();
    test_frames();
    test_overload();
    test_close_paths();
#if LOCAL_SERVER_MAX_CLIENTS >= 4
    test_queue_overflow();
#endif
    test_tx();
    test_idle_timeout();
    char acName[40];
    snprintf(acName, sizeof acName, "local_server (%d client%s)", MAXC, MAXC == 1 ? "" : "s");
    return tcheck_summary(acName);
}
