// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: default event loop - handlers are captured, the test
 * delivers WIFI_EVENT / IP_EVENT itself (mock_net.h). */
#pragma once
#include <stdint.h>
#include "esp_err.h"

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base, int32_t id, void *data);
typedef void *esp_event_handler_instance_t;

#define ESP_EVENT_ANY_ID (-1)

extern esp_event_base_t WIFI_EVENT;
extern esp_event_base_t IP_EVENT;
enum { IP_EVENT_STA_GOT_IP = 0 };

esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                              esp_event_handler_t handler, void *arg,
                                              esp_event_handler_instance_t *instance);
