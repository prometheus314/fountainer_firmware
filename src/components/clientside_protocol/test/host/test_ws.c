// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host test of fp_ws.c against a recorded stand-in of the ESP-IDF websocket
 * client (test/host/mocks): client configuration, event mapping, reassembly of
 * chunked text frames, the send path and the NULL guards. The test plays the
 * IDF client task by calling the registered event handler directly.
 * Build: run_host_tests.sh. */
#include "fp_ws.h"

#include "esp_websocket_client.h"
#include "esp_transport_ws.h"

#include "test_common.h"

/* ---- recorded IDF client ----------------------------------------------------- */

struct esp_websocket_client { int unused; };
static struct esp_websocket_client g_client;

static struct {
    bool  init_fail;                 /* esp_websocket_client_init returns NULL  */
    int   inits, starts, stops, destroys, registers;
    esp_err_t start_result;
    char  uri[512], headers[512], subprotocol[32];
    const char *cert_pem, *client_cert, *client_key;
    int   reconnect_ms, network_ms, buffer_size, task_stack;
    esp_event_handler_t handler;     /* fp_ws.c ws_event                        */
    void *handler_arg;
    int   handler_event;
    bool  connected;
    int   sends;                     /* esp_websocket_client_send_text calls    */
    char  sent[4096];
    int   sent_len;
    TickType_t send_timeout;
    int   send_result;               /* -2: return len; otherwise this value    */
} idf;

esp_websocket_client_handle_t esp_websocket_client_init(
    const esp_websocket_client_config_t *c) {
    idf.inits++;
    if (idf.init_fail) return NULL;
    /* The real client copies the strings during init; fp_ws passes stack
     * buffers, so the copy must happen here and not later. */
    snprintf(idf.uri, sizeof idf.uri, "%s", c->uri ? c->uri : "");
    snprintf(idf.headers, sizeof idf.headers, "%s", c->headers ? c->headers : "");
    snprintf(idf.subprotocol, sizeof idf.subprotocol, "%s",
             c->subprotocol ? c->subprotocol : "");
    idf.cert_pem = c->cert_pem; idf.client_cert = c->client_cert;
    idf.client_key = c->client_key;
    idf.reconnect_ms = c->reconnect_timeout_ms; idf.network_ms = c->network_timeout_ms;
    idf.buffer_size = c->buffer_size; idf.task_stack = c->task_stack;
    return &g_client;
}
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *arg) {
    (void)client;
    idf.registers++;
    idf.handler_event = event; idf.handler = handler; idf.handler_arg = arg;
    return ESP_OK;
}
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c) {
    (void)c; idf.starts++; return idf.start_result;
}
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c) {
    (void)c; idf.stops++; return ESP_OK;
}
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t c) {
    (void)c; idf.destroys++; return ESP_OK;
}
bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c) {
    (void)c; return idf.connected;
}
int esp_websocket_client_send_text(esp_websocket_client_handle_t c, const char *data,
                                   int len, TickType_t timeout) {
    (void)c;
    idf.sends++;
    idf.sent_len = len; idf.send_timeout = timeout;
    snprintf(idf.sent, sizeof idf.sent, "%.*s", len, data);
    return idf.send_result == -2 ? len : idf.send_result;
}

/* ---- event sink of the wrapper (what fp_task.c on_ws would receive) ----------- */

static struct {
    int    connected, disconnected, data;
    char  *last;            /* copy of the last DATA payload                    */
    size_t last_len;
    bool   last_terminated; /* data[len] == '\0' at callback time               */
    void  *user;
} ev;
static int g_user;

/* on_event — fp_ws_event_cb under test. */
static void on_event(fp_ws_event_t e, const char *data, size_t len, void *user) {
    ev.user = user;
    switch (e) {
        case FP_WS_CONNECTED:    ev.connected++; break;
        case FP_WS_DISCONNECTED: ev.disconnected++; break;
        case FP_WS_DATA:
            ev.data++;
            free(ev.last);
            ev.last = malloc(len + 1);
            memcpy(ev.last, data, len);
            ev.last[len] = '\0';
            ev.last_len = len;
            ev.last_terminated = data[len] == '\0';
            break;
    }
}

/* ev_reset — forget the recorded wrapper events. */
static void ev_reset(void) {
    free(ev.last);
    memset(&ev, 0, sizeof ev);
}

/* fire — deliver a plain IDF event (no payload) to the registered handler. */
static void fire(int id) {
    esp_websocket_event_data_t d = {0};
    idf.handler(idf.handler_arg, "WEBSOCKET_EVENTS", id, &d);
}

/* chunk — deliver one DATA event: `n` payload bytes at `offset` of a frame with
 * `total` payload bytes. The chunk is copied into an exactly sized heap block
 * without terminator, as the IDF client hands out raw buffer slices. */
static void chunk(uint8_t op, const char *p, int n, int offset, int total) {
    char *raw = malloc(n > 0 ? (size_t)n : 1);
    if (n > 0) memcpy(raw, p, (size_t)n);
    esp_websocket_event_data_t d = {0};
    d.data_ptr = raw; d.data_len = n; d.op_code = op;
    d.payload_len = total; d.payload_offset = offset; d.fin = true;
    idf.handler(idf.handler_arg, "WEBSOCKET_EVENTS", WEBSOCKET_EVENT_DATA, &d);
    free(raw);
}

/* frame — deliver a complete single-chunk text frame. */
static void frame(const char *txt) {
    chunk(WS_TRANSPORT_OPCODES_TEXT, txt, (int)strlen(txt), 0, (int)strlen(txt));
}

/* base_cfg — connection settings as task_com.c would fill them. */
static fp_config_t base_cfg(void) {
    fp_config_t c = {0};
    c.server_host = "server.example.com"; c.server_port = 8443; c.server_path = "/ws";
    c.ca_pem = "CA-PEM"; c.client_cert_pem = "CERT-PEM"; c.client_key_pem = "KEY-PEM";
    c.device_id = T_DID; c.bearer_token = "tok-123";
    return c;
}

/* test_create — configuration handed to the IDF client. */
static void test_create(void) {
    t_section("create / start / destroy");
    memset(&idf, 0, sizeof idf);
    idf.send_result = -2;
    fp_config_t cfg = base_cfg();
    fp_ws_t *w = fp_ws_create(&cfg, on_event, &g_user);
    CHECK(w != NULL && idf.inits == 1, "wrapper created, client initialised once");
    CHECK(strcmp(idf.uri, "wss://server.example.com:8443/ws?device_id=" T_DID) == 0,
          "URI with CA: %s", idf.uri);
    CHECK(strcmp(idf.headers, "Authorization: Bearer tok-123\r\n") == 0, "bearer header");
    CHECK(strcmp(idf.subprotocol, "fountain") == 0, "subprotocol");
    CHECK(idf.cert_pem == cfg.ca_pem && idf.client_cert == cfg.client_cert_pem &&
          idf.client_key == cfg.client_key_pem, "CA pinning + client certificate/key");
    CHECK(idf.reconnect_ms == 10000 && idf.network_ms == 10000, "10 s timeouts");
    CHECK(idf.buffer_size == 1024 && idf.task_stack == 8192, "buffer and task stack");
    CHECK(idf.registers == 1 && idf.handler != NULL &&
          idf.handler_event == WEBSOCKET_EVENT_ANY, "handler registered for all events");
    CHECK(idf.starts == 0, "create does not connect");

    CHECK(fp_ws_start(w) && idf.starts == 1, "start");
    idf.start_result = ESP_FAIL;
    CHECK(!fp_ws_start(w) && idf.starts == 2, "start failure is reported");
    CHECK(!fp_ws_restart(w) && idf.stops == 1 && idf.starts == 3,
          "restart = stop + start, failure reported");
    idf.start_result = ESP_OK;
    CHECK(fp_ws_restart(w) && idf.stops == 2 && idf.starts == 4, "restart ok");
    fp_ws_destroy(w);
    CHECK(idf.stops == 3 && idf.destroys == 1, "destroy stops and frees the client");

    /* Without CA the connection is plain ws:// (bench setups only). */
    cfg.ca_pem = NULL;
    w = fp_ws_create(&cfg, on_event, &g_user);
    CHECK(w && strncmp(idf.uri, "ws://server.example.com:8443/ws?", 32) == 0 &&
          idf.cert_pem == NULL, "no CA -> ws://");
    fp_ws_destroy(w);

    idf.init_fail = true;
    CHECK(fp_ws_create(&cfg, on_event, &g_user) == NULL, "client init failure -> NULL");
    idf.init_fail = false;

    /* NULL wrapper is tolerated everywhere. */
    int sends = idf.sends;
    CHECK(!fp_ws_start(NULL) && !fp_ws_restart(NULL) && !fp_ws_send(NULL, "{}"),
          "NULL wrapper: start/restart/send return false");
    fp_ws_destroy(NULL);
    CHECK(idf.sends == sends, "NULL wrapper: nothing reached the client");
}

/* test_events — event mapping and reassembly. */
static void test_events(void) {
    t_section("events and frame reassembly");
    memset(&idf, 0, sizeof idf);
    idf.send_result = -2;
    fp_config_t cfg = base_cfg();
    fp_ws_t *w = fp_ws_create(&cfg, on_event, &g_user);
    ev_reset();

    fire(WEBSOCKET_EVENT_CONNECTED);
    CHECK(ev.connected == 1 && ev.user == &g_user, "CONNECTED forwarded with user pointer");
    fire(WEBSOCKET_EVENT_ERROR);
    fire(WEBSOCKET_EVENT_CLOSED);
    fire(WEBSOCKET_EVENT_BEFORE_CONNECT);
    CHECK(ev.connected == 1 && ev.disconnected == 0 && ev.data == 0,
          "ERROR / CLOSED / BEFORE_CONNECT raise nothing");

    frame("{\"type\":\"ota_none\"}");
    CHECK(ev.data == 1 && strcmp(ev.last, "{\"type\":\"ota_none\"}") == 0 &&
          ev.last_len == 19, "single-chunk text frame delivered");
    CHECK(ev.last_terminated, "payload is NUL-terminated for the JSON parser");

    /* One frame in three chunks (payload larger than the client buffer). */
    const char *msg = "{\"type\":\"dp_read\",\"names\":[\"A\",\"B\"]}";
    int total = (int)strlen(msg);
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg, 10, 0, total);
    CHECK(ev.data == 0, "first chunk: nothing delivered yet");
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg + 10, 15, 10, total);
    CHECK(ev.data == 0, "middle chunk: nothing delivered yet");
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg + 25, total - 25, 25, total);
    CHECK(ev.data == 1 && strcmp(ev.last, msg) == 0 && ev.last_len == (size_t)total,
          "three chunks reassembled into one frame");

    /* Continuation opcode on the follow-up chunks. */
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg, 20, 0, total);
    chunk(WS_TRANSPORT_OPCODES_CONT, msg + 20, total - 20, 20, total);
    CHECK(ev.data == 1 && strcmp(ev.last, msg) == 0, "continuation chunk appended");

    /* Control and binary frames never reach the session, also mid-frame. */
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_PING, "ping", 4, 0, 4);
    chunk(WS_TRANSPORT_OPCODES_PONG, "pong", 4, 0, 4);
    chunk(WS_TRANSPORT_OPCODES_BINARY, "\x01\x02", 2, 0, 2);
    chunk(WS_TRANSPORT_OPCODES_CLOSE, "\x03\xe8", 2, 0, 2);
    CHECK(ev.data == 0, "ping / pong / binary / close are dropped");
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg, 10, 0, total);
    chunk(WS_TRANSPORT_OPCODES_PING, "ping", 4, 0, 4);
    chunk(WS_TRANSPORT_OPCODES_TEXT, msg + 10, total - 10, 10, total);
    CHECK(ev.data == 1 && strcmp(ev.last, msg) == 0,
          "a ping between two chunks does not disturb the frame");

    /* Empty text frame: nothing to deliver. */
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_TEXT, "", 0, 0, 0);
    CHECK(ev.data == 0, "empty text frame is not delivered");

    /* A frame abandoned half-way is dropped when the next frame starts ... */
    chunk(WS_TRANSPORT_OPCODES_TEXT, "{\"type\":\"comm", 13, 0, 500);
    frame("{\"type\":\"ota_none\"}");
    CHECK(ev.data == 1 && strcmp(ev.last, "{\"type\":\"ota_none\"}") == 0,
          "new frame start discards a stale partial frame");
    /* ... and on disconnect. */
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_TEXT, "{\"type\":\"comm", 13, 0, 500);
    fire(WEBSOCKET_EVENT_DISCONNECTED);
    CHECK(ev.disconnected == 1 && ev.data == 0, "DISCONNECTED forwarded");
    fire(WEBSOCKET_EVENT_CONNECTED);
    frame("{\"a\":1}");
    CHECK(ev.data == 1 && strcmp(ev.last, "{\"a\":1}") == 0,
          "partial frame of the old connection does not leak into the new one");
    /* ... and on a watchdog restart. */
    ev_reset();
    chunk(WS_TRANSPORT_OPCODES_TEXT, "{\"type\":\"comm", 13, 0, 500);
    fp_ws_restart(w);
    chunk(WS_TRANSPORT_OPCODES_TEXT, "and\"}", 5, 13, 18);
    CHECK(ev.data == 1 && strcmp(ev.last, "and\"}") == 0,
          "restart drops the partial frame (the tail alone is not valid JSON)");

    /* Large frame: 100 kB in 1 kB chunks, buffer grows, content intact. */
    int big = 100000;
    char *payload = malloc((size_t)big + 1);
    for (int i = 0; i < big; i++) payload[i] = (char)('a' + i % 26);
    payload[big] = '\0';
    ev_reset();
    for (int off = 0; off < big; off += 1000)
        chunk(WS_TRANSPORT_OPCODES_TEXT, payload + off, 1000, off, big);
    CHECK(ev.data == 1 && ev.last_len == (size_t)big && memcmp(ev.last, payload, big) == 0,
          "100 kB frame in 100 chunks reassembled");
    /* The buffer is reused: a short frame afterwards is clean. */
    frame("{\"b\":2}");
    CHECK(ev.data == 2 && strcmp(ev.last, "{\"b\":2}") == 0 && ev.last_len == 7,
          "short frame after a large one carries no leftovers");
    free(payload);

    /* Back-to-back frames. */
    ev_reset();
    for (int i = 0; i < 50; i++) frame("{\"n\":1}");
    CHECK(ev.data == 50, "50 consecutive frames, 50 deliveries");

    ev_reset();
    fp_ws_destroy(w);
}

/* test_send — send path. */
static void test_send(void) {
    t_section("send");
    memset(&idf, 0, sizeof idf);
    idf.send_result = -2;
    fp_config_t cfg = base_cfg();
    fp_ws_t *w = fp_ws_create(&cfg, on_event, &g_user);

    idf.connected = false;
    CHECK(!fp_ws_send(w, "{\"x\":1}") && idf.sends == 0,
          "not connected: refused without touching the client");
    idf.connected = true;
    CHECK(fp_ws_send(w, "{\"x\":1}") && idf.sends == 1, "connected: sent");
    CHECK(idf.sent_len == 7 && strcmp(idf.sent, "{\"x\":1}") == 0,
          "full text, length without terminator");
    CHECK(idf.send_timeout == pdMS_TO_TICKS(10000), "bounded 10 s send timeout");
    idf.send_result = 3;
    CHECK(!fp_ws_send(w, "{\"x\":1}"), "short write is a failure");
    idf.send_result = -1;
    CHECK(!fp_ws_send(w, "{\"x\":1}"), "client error is a failure");
    idf.send_result = 0;
    CHECK(!fp_ws_send(w, "{\"x\":1}"), "timeout (0 bytes) is a failure");
    idf.send_result = -2;
    CHECK(fp_ws_send(w, "") && idf.sent_len == 0, "empty text: 0 of 0 bytes is success");
    fp_ws_destroy(w);
}

int main(void) {
    test_create();
    test_events();
    test_send();
    return t_done("WS TEST");
}
