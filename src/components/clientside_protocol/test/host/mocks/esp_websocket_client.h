// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for esp_websocket_client.h (test/host only): the subset of the
 * ESP-IDF client API that fp_ws.c uses. The functions are implemented by the
 * test (test_ws.c), which records the calls and plays the client task. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_event.h"
#include "freertos/FreeRTOS.h"

typedef int esp_err_t;
#define ESP_OK   0
#define ESP_FAIL (-1)

typedef struct esp_websocket_client *esp_websocket_client_handle_t;

typedef enum {
    WEBSOCKET_EVENT_ANY = -1,
    WEBSOCKET_EVENT_ERROR = 0,
    WEBSOCKET_EVENT_CONNECTED,
    WEBSOCKET_EVENT_DISCONNECTED,
    WEBSOCKET_EVENT_DATA,
    WEBSOCKET_EVENT_CLOSED,
    WEBSOCKET_EVENT_BEFORE_CONNECT,
} esp_websocket_event_id_t;

typedef struct {
    const char *data_ptr;      /* payload chunk (NOT NUL-terminated)            */
    int         data_len;      /* bytes in this chunk                           */
    bool        fin;
    uint8_t     op_code;
    int         payload_len;   /* total payload of the frame                    */
    int         payload_offset;/* offset of this chunk inside the frame         */
} esp_websocket_event_data_t;

typedef struct {
    const char *uri;
    const char *cert_pem;
    const char *client_cert;
    const char *client_key;
    const char *headers;
    const char *subprotocol;
    int         reconnect_timeout_ms;
    int         network_timeout_ms;
    int         buffer_size;
    int         task_stack;
} esp_websocket_client_config_t;

esp_websocket_client_handle_t esp_websocket_client_init(
    const esp_websocket_client_config_t *config);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        esp_websocket_event_id_t event,
                                        esp_event_handler_t handler, void *arg);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client);
bool      esp_websocket_client_is_connected(esp_websocket_client_handle_t client);
int       esp_websocket_client_send_text(esp_websocket_client_handle_t client,
                                         const char *data, int len, TickType_t timeout);
