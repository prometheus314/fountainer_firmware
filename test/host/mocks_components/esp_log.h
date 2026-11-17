// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: ESP_LOGx are no-ops; the vprintf hook (esp_log_set_vprintf) is
 * kept so logging_bridge.c can install its capture function. The test feeds
 * lines through mock_esp_log_write(), which calls the installed hook the
 * way esp_log_write() does on the target.
 */
#pragma once
#include <stdarg.h>

#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_LOGV(tag, ...) ((void)(tag))

typedef int (*vprintf_like_t)(const char *, va_list);

vprintf_like_t esp_log_set_vprintf(vprintf_like_t fn);   /* mocks_components.c */
int mock_esp_log_write(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
