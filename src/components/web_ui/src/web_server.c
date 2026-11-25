// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * web_server — the HTTP instance behind web_ui.h.
 *
 * Routes (all behind the Basic-Auth gate):
 *   GET  /              page (web/index.html via web_pages_gen.c)
 *   GET  /api/status    {"state","size","crc","error","max","ticks","tick_max_ms","mem_free","mem_min_free","stack_free"}
 *   GET  /api/script    stored script as text/plain (chunked)
 *   POST /api/script    body = script text  -> scripting_save   ("Speichern")
 *   POST /api/activate  -> Script_Command 2                       ("Aktivieren")
 *   POST /api/reset     -> Script_Command 3                       ("Zuruecksetzen")
 *   POST /api/stop      -> Script_Command 4
 * Handlers run in httpd's task; the scripting mutex serialises them against
 * the protocol tasks. Bodies are read into a transient heap buffer sized by
 * Content-Length, never into a static one — RAM is the scarce resource here.
 * Body limit = script_store_max_bytes() (4 kB NVS tier / 16 kB partition).
 */
#include "web_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_timer.h"

#include "datapoints.h"
#include "event_manager.h"
#include "logging.h"
#include "scripting.h"
#include "web_auth.h"

extern const char     g_web_index_html[];      /* web_pages_gen.c */
extern const unsigned g_web_index_html_len;

static httpd_handle_t s_hd;
static bool           s_bWlan;
static web_lockout_t  s_stLock;

/* now_ms — monotonic milliseconds for the lockout.
 * Called by: auth_gate
 */
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* creds_get — snapshot Web_User/Web_Password under the datapoint lock.
 * An empty Web_User means WEB_AUTH_DEFAULT_USER.
 * Called by: auth_gate
 * Calls: dp_lock/dp_unlock
 */
static void creds_get(char *user, char *pass)
{
    user[0] = pass[0] = '\0';
    if (dp_lock(pdMS_TO_TICKS(100))) {
        strncpy(user, DP_REF(Web_User), DP_STR_MAX - 1);     user[DP_STR_MAX - 1] = '\0';
        strncpy(pass, DP_REF(Web_Password), DP_STR_MAX - 1); pass[DP_STR_MAX - 1] = '\0';
        dp_unlock();
    }
    if (user[0] == '\0') strcpy(user, WEB_AUTH_DEFAULT_USER);
}

/* auth_gate — Basic-Auth + lockout. Sends the error response itself and
 * returns false when the handler must stop.
 *
 *   403  no Web_Password configured (login disabled by design)
 *   429  locked after WEB_AUTH_MAX_FAILS consecutive failures
 *   401  missing/invalid credentials (+ WWW-Authenticate -> browser prompt)
 * A request WITHOUT an Authorization header is the browser's normal first
 * round trip and does not count as a failure.
 * Called by: every URI handler
 * Calls: creds_get, web_lockout_*, httpd_req_get_hdr_value_*, web_auth_check
 */
static bool auth_gate(httpd_req_t *req)
{
    char user[DP_STR_MAX], pass[DP_STR_MAX];
    creds_get(user, pass);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (pass[0] == '\0') {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "login disabled: set the Web_Password datapoint first");
        return false;
    }
    int64_t now = now_ms();
    if (!web_lockout_allowed(&s_stLock, now)) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        httpd_resp_set_hdr(req, "Retry-After", "60");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "login locked, retry later");
        return false;
    }
    char hdr[320];
    size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    bool present = len > 0;
    bool ok = false;
    if (present && len < sizeof hdr &&
        httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof hdr) == ESP_OK)
        ok = web_auth_check(hdr, user, pass);
    if (ok) { web_lockout_success(&s_stLock); return true; }

    if (present) {
        bool locked = web_lockout_fail(&s_stLock, now);
        DP_REF(Web_Auth_Failures) = s_stLock.total_fails;
        LOG_EMIT2(LOG_LEVEL_WARN, LOG_MOD_WEB, LOG_EVT_WEB_AUTH_FAIL,
                  s_stLock.total_fails, locked, "web login failed");
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Fountainer\", charset=\"UTF-8\"");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "unauthorized");
    return false;
}

/* send_json — small JSON reply from a stack buffer.
 * Called by: status/command handlers
 */
static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

/* send_result — {"ok":true} or {"ok":false,"error":"..."} (400).
 * Called by: command handlers, h_script_post
 */
static esp_err_t send_result(httpd_req_t *req, bool ok, const char *err)
{
    char buf[96];
    if (ok) return send_json(req, "200 OK", "{\"ok\":true}");
    snprintf(buf, sizeof buf, "{\"ok\":false,\"error\":\"%s\"}", err ? err : "failed");
    return send_json(req, "400 Bad Request", buf);
}

/* h_index — the page.
 * Called by: httpd
 */
static esp_err_t h_index(httpd_req_t *req)
{
    if (!auth_gate(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, g_web_index_html, (ssize_t)g_web_index_html_len);
}

/* h_status — Script_* snapshot as JSON.
 * Called by: httpd
 */
static esp_err_t h_status(httpd_req_t *req)
{
    if (!auth_gate(req)) return ESP_OK;
    char err[DP_STR_MAX] = "";
    if (dp_lock(pdMS_TO_TICKS(100))) {
        strncpy(err, DP_REF(Script_Error), sizeof err - 1);
        dp_unlock();
    }
    char buf[256];
    snprintf(buf, sizeof buf,
             "{\"state\":%u,\"size\":%u,\"crc\":\"%08lX\",\"error\":\"%s\",\"max\":%u,"
             "\"ticks\":%lu,\"tick_max_ms\":%u,\"mem_free\":%lu,\"mem_min_free\":%lu,\"stack_free\":%lu}",
             (unsigned)DP_REF(Script_State), (unsigned)DP_REF(Script_Size),
             (unsigned long)DP_REF(Script_CRC), err, (unsigned)script_store_max_bytes(),
             (unsigned long)DP_REF(Script_Tick_Count), (unsigned)DP_REF(Script_Tick_Max_Ms),
             (unsigned long)DP_REF(Script_Mem_Free), (unsigned long)DP_REF(Script_Mem_Min_Free),
             (unsigned long)DP_REF(Script_Stack_Free));
    return send_json(req, "200 OK", buf);
}

/* h_script_get — stored script as text/plain (empty body when none).
 * Called by: httpd
 * Calls: script_store_meta_get, scripting_read_range, httpd_resp_send_chunk
 */
static esp_err_t h_script_get(httpd_req_t *req)
{
    if (!auth_gate(req)) return ESP_OK;
    /* Streamed in 1-kB pieces: no whole-body buffer (up to 16 kB) on the heap. */
    script_meta_t m;
    script_store_meta_get(&m);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    char piece[1024];
    for (size_t off = 0; off < m.size; ) {
        size_t n = m.size - off; if (n > sizeof piece) n = sizeof piece;
        if (scripting_read_range(piece, off, n) != (int)n) break;
        if (httpd_resp_send_chunk(req, piece, (ssize_t)n) != ESP_OK) return ESP_FAIL;
        off += n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* read_body — receive the full request body into buf (<= cap bytes).
 * Returns the length, -1 on a socket error, -2 when the body is too large.
 * Called by: h_script_post
 * Calls: httpd_req_recv
 */
static int read_body(httpd_req_t *req, char *buf, size_t cap)
{
    size_t total = req->content_len;
    if (total > cap) return -2;
    size_t got = 0;
    int retries = 3;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && retries-- > 0) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return (int)got;
}

/* h_script_post — "Speichern": body -> scripting_save.
 * Called by: httpd
 * Calls: read_body, scripting_save
 */
static esp_err_t h_script_post(httpd_req_t *req)
{
    if (!auth_gate(req)) return ESP_OK;
    if (req->content_len > WEB_UI_MAX_BODY)
        return send_json(req, "413 Payload Too Large", "{\"ok\":false,\"error\":\"too_large\"}");
    size_t cap = req->content_len ? req->content_len : 1;   /* exact size: 1-4 kB typical */
    char *buf = malloc(cap);
    if (!buf) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "no memory");
    }
    int n = read_body(req, buf, cap);
    esp_err_t e;
    if (n < 0) {
        e = send_result(req, false, n == -2 ? "too_large" : "recv_failed");
    } else {
        const char *err = NULL;
        bool ok = scripting_save(buf, (size_t)n, &err);
        e = send_result(req, ok, err);
    }
    free(buf);
    return e;
}

/* h_command — shared body of the activate/reset/stop routes (user_ctx = cmd).
 * Called by: httpd
 * Calls: scripting_command
 */
static esp_err_t h_command(httpd_req_t *req)
{
    if (!auth_gate(req)) return ESP_OK;
    uint8_t cmd = (uint8_t)(uintptr_t)req->user_ctx;
    const char *err = NULL;
    bool ok = scripting_command(cmd, &err);
    return send_result(req, ok, err);
}

static const httpd_uri_t s_astRoutes[] = {
    { .uri = "/",             .method = HTTP_GET,  .handler = h_index },
    { .uri = "/api/status",   .method = HTTP_GET,  .handler = h_status },
    { .uri = "/api/script",   .method = HTTP_GET,  .handler = h_script_get },
    { .uri = "/api/script",   .method = HTTP_POST, .handler = h_script_post },
    { .uri = "/api/activate", .method = HTTP_POST, .handler = h_command,
      .user_ctx = (void *)(uintptr_t)SCRIPT_CMD_ACTIVATE },
    { .uri = "/api/reset",    .method = HTTP_POST, .handler = h_command,
      .user_ctx = (void *)(uintptr_t)SCRIPT_CMD_RESET },
    { .uri = "/api/stop",     .method = HTTP_POST, .handler = h_command,
      .user_ctx = (void *)(uintptr_t)SCRIPT_CMD_STOP },
};

/* server_start — create the HTTP instance and register the routes.
 * Called by: apply
 * Calls: httpd_start, httpd_register_uri_handler
 */
static void server_start(void)
{
    if (s_hd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port      = WEB_UI_PORT;
    cfg.ctrl_port        = WEB_UI_CTRL_PORT;
    cfg.max_open_sockets = 3;          /* page + 2 fetches in flight */
    cfg.max_uri_handlers = sizeof s_astRoutes / sizeof s_astRoutes[0];
    cfg.stack_size       = WEB_UI_TASK_STACK;
    cfg.task_priority    = WEB_UI_TASK_PRIO;
    cfg.lru_purge_enable = true;
    cfg.core_id          = tskNO_AFFINITY;
    esp_err_t e = httpd_start(&s_hd, &cfg);
    if (e != ESP_OK) {
        s_hd = NULL;
        LOG_EMIT2(LOG_LEVEL_ERROR, LOG_MOD_WEB, LOG_EVT_WEB_STOPPED, 2, e, "httpd_start failed");
        return;
    }
    for (size_t i = 0; i < sizeof s_astRoutes / sizeof s_astRoutes[0]; i++)
        httpd_register_uri_handler(s_hd, &s_astRoutes[i]);
    web_lockout_init(&s_stLock);
    LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_WEB, LOG_EVT_WEB_STARTED, WEB_UI_PORT, 0, "web ui up");
}

/* server_stop — tear the instance down (reason 0 = disabled, 1 = WLAN lost).
 * Called by: apply
 * Calls: httpd_stop
 */
static void server_stop(uint8_t reason)
{
    if (!s_hd) return;
    httpd_handle_t hd = s_hd;
    s_hd = NULL;
    httpd_stop(hd);
    LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_WEB, LOG_EVT_WEB_STOPPED, reason, 0, "web ui down");
}

/* apply — reconcile "should run" (WLAN up AND Web_Enabled) with "is running".
 * Called by: on_event, web_ui_init
 * Calls: server_start, server_stop
 */
static void apply(void)
{
    bool want = s_bWlan && DP_REF(Web_Enabled) != 0;
    if (want && !s_hd) server_start();
    else if (!want && s_hd) server_stop(s_bWlan ? 0 : 1);
}

/* on_event — WLAN edges + datapoint writes (Web_Enabled may have changed).
 * Runs in the event-manager task; httpd_start/stop are quick there.
 * Called by: event_manager
 * Calls: apply
 */
static void on_event(system_event_t eEvent, const void *pvPayload, size_t szLen)
{
    (void)pvPayload; (void)szLen;
    if (eEvent == EVT_WLAN_CONNECTED)         s_bWlan = true;
    else if (eEvent == EVT_WLAN_DISCONNECTED) s_bWlan = false;
    apply();
}

/* web_ui_init — subscribe and start if the conditions already hold.
 * Called by: main_init (after local_server_init)
 * Calls: event_manager_subscribe, apply
 */
esp_err_t web_ui_init(bool wlan_up)
{
    s_bWlan = wlan_up;
    event_manager_subscribe(EVT_WLAN_CONNECTED, on_event);
    event_manager_subscribe(EVT_WLAN_DISCONNECTED, on_event);
    event_manager_subscribe(EVT_DP_WRITTEN, on_event);
    apply();
    return ESP_OK;
}
