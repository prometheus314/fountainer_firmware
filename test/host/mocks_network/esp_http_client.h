// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: HTTP client configuration as consumed by ota_task.c. */
#pragma once
#include <stdbool.h>

typedef struct {
    const char *url;
    int         timeout_ms;
    bool        keep_alive_enable;
    const char *cert_pem;
    const char *client_cert_pem;
    const char *client_key_pem;
} esp_http_client_config_t;
