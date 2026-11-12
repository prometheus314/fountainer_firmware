// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for esp_event.h (test/host only): just the handler types used
 * by fp_ws.c. */
#pragma once

#include <stdint.h>

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base, int32_t id,
                                    void *data);
