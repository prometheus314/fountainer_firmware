// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_log — thin log shim: ESP_LOGx on the target, printf on the host.
 * Keeps fp_session/fp_envelope/fp_auth host-compilable.
 * FP_LOGI/W/E(tag, fmt, ...) — same signature as ESP_LOGx. On the target these
 * lines also reach the structured log ring via the ESP-IDF log hook
 * (logging_bridge_hook_esp_log captures W/E levels). Used by fp_session.c. */
#pragma once

#if defined(ESP_PLATFORM)
#include "esp_log.h"
#define FP_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define FP_LOGW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#define FP_LOGE(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)
#elif defined(FP_LOG_SILENT)
/* Host builds that drive the session thousands of times (allocation-failure
 * sweeps in test/host) define FP_LOG_SILENT: arguments are still evaluated and
 * type-checked, nothing is printed. */
#include <stdarg.h>
/* fp_log_sink — swallow one log line (FP_LOG_SILENT host builds only). */
static inline void fp_log_sink(const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static inline void fp_log_sink(const char *tag, const char *fmt, ...)
{
    (void)tag; (void)fmt;
}
#define FP_LOGI(tag, fmt, ...) fp_log_sink(tag, fmt, ##__VA_ARGS__)
#define FP_LOGW(tag, fmt, ...) fp_log_sink(tag, fmt, ##__VA_ARGS__)
#define FP_LOGE(tag, fmt, ...) fp_log_sink(tag, fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#define FP_LOGI(tag, fmt, ...) fprintf(stdout, "[I %s] " fmt "\n", tag, ##__VA_ARGS__)
#define FP_LOGW(tag, fmt, ...) fprintf(stdout, "[W %s] " fmt "\n", tag, ##__VA_ARGS__)
#define FP_LOGE(tag, fmt, ...) fprintf(stderr, "[E %s] " fmt "\n", tag, ##__VA_ARGS__)
#endif
