// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for esp_log.h (test/host only): the ESP_LOGx macros type-check
 * their arguments and print nothing. */
#pragma once

/* esp_log_mock_sink — swallow one log line. */
static inline void esp_log_mock_sink(const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static inline void esp_log_mock_sink(const char *tag, const char *fmt, ...)
{
    (void)tag; (void)fmt;
}
#define ESP_LOGE(tag, fmt, ...) esp_log_mock_sink(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) esp_log_mock_sink(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) esp_log_mock_sink(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) esp_log_mock_sink(tag, fmt, ##__VA_ARGS__)
