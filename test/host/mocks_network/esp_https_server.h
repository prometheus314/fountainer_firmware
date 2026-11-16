// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: esp_https_server / esp_http_server subset used by
 * local_server.c. Nothing listens: the test calls the registered URI handler
 * with hand-built requests, scripts the inbound WebSocket frame and inspects
 * what the server queued or sent (mock_net.h). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef void *httpd_handle_t;

#define HTTP_GET 1

typedef struct httpd_req {
    httpd_handle_t handle;
    int            method;
    void          *sess_ctx;
    void         (*free_ctx)(void *);
    int            mock_sockfd;
} httpd_req_t;

typedef enum {
    HTTPD_WS_TYPE_CONTINUE = 0x0,
    HTTPD_WS_TYPE_TEXT     = 0x1,
    HTTPD_WS_TYPE_BINARY   = 0x2,
    HTTPD_WS_TYPE_CLOSE    = 0x8,
    HTTPD_WS_TYPE_PING     = 0x9,
    HTTPD_WS_TYPE_PONG     = 0xA,
} httpd_ws_type_t;

typedef struct {
    bool            final;
    bool            fragmented;
    httpd_ws_type_t type;
    uint8_t        *payload;
    size_t          len;
} httpd_ws_frame_t;

typedef struct {
    const char *uri;
    int         method;
    esp_err_t (*handler)(httpd_req_t *r);
    void       *user_ctx;
    bool        is_websocket;
    bool        handle_ws_control_frames;
    const char *supported_subprotocol;
} httpd_uri_t;

typedef struct {
    unsigned task_priority;
    int      core_id;
    uint16_t ctrl_port;
    uint16_t max_open_sockets;
    bool     lru_purge_enable;
} httpd_config_t;

typedef struct {
    httpd_config_t httpd;
    const uint8_t *servercert;
    size_t         servercert_len;
    const uint8_t *cacert_pem;
    size_t         cacert_len;
    const uint8_t *prvtkey_pem;
    size_t         prvtkey_len;
    uint16_t       port_secure;
    bool           session_tickets;
} httpd_ssl_config_t;

/* Defaults deliberately differ from what local_server.c must configure
 * (LRU purge on, tickets on) so the test proves the explicit settings. */
#define HTTPD_SSL_CONFIG_DEFAULT()                                             \
    { .httpd = { .task_priority = 5, .max_open_sockets = 4,                    \
                 .lru_purge_enable = true, .ctrl_port = 32768 },               \
      .port_secure = 443, .session_tickets = true }

typedef void (*httpd_work_fn_t)(void *arg);

esp_err_t httpd_ssl_start(httpd_handle_t *handle, httpd_ssl_config_t *config);
esp_err_t httpd_ssl_stop(httpd_handle_t handle);
esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri);
esp_err_t httpd_ws_recv_frame(httpd_req_t *req, httpd_ws_frame_t *pkt, size_t max_len);
esp_err_t httpd_ws_send_frame_async(httpd_handle_t hd, int fd, httpd_ws_frame_t *frame);
esp_err_t httpd_queue_work(httpd_handle_t handle, httpd_work_fn_t work, void *arg);
esp_err_t httpd_sess_trigger_close(httpd_handle_t handle, int sockfd);
int       httpd_req_to_sockfd(httpd_req_t *r);
