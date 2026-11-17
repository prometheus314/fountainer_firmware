// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Recording event_manager_publish() / logging_emit() — see stub_event_log.h.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "stub_event_log.h"

stub_event_t g_stub_events[STUB_REC_MAX];
int          g_stub_event_count;
esp_err_t    g_stub_publish_ret = ESP_OK;
stub_log_t   g_stub_logs[STUB_REC_MAX];
int          g_stub_log_count;

void stub_rec_clear(void)
{
    g_stub_event_count = 0;
    g_stub_log_count = 0;
}

int stub_event_n(system_event_t ev)
{
    int n = 0;
    for (int i = 0; i < g_stub_event_count; i++) if (g_stub_events[i].ev == ev) n++;
    return n;
}

int stub_log_n(uint16_t event)
{
    int n = 0;
    for (int i = 0; i < g_stub_log_count; i++) if (g_stub_logs[i].event == event) n++;
    return n;
}

const stub_event_t *stub_event_last(system_event_t ev)
{
    for (int i = g_stub_event_count - 1; i >= 0; i--)
        if (g_stub_events[i].ev == ev) return &g_stub_events[i];
    return NULL;
}

const stub_log_t *stub_log_last(uint16_t event)
{
    for (int i = g_stub_log_count - 1; i >= 0; i--)
        if (g_stub_logs[i].event == event) return &g_stub_logs[i];
    return NULL;
}

esp_err_t event_manager_publish(system_event_t eEvent, const void *pvData, size_t szLen)
{
    if (g_stub_event_count < STUB_REC_MAX) {
        stub_event_t *e = &g_stub_events[g_stub_event_count++];
        memset(e, 0, sizeof *e);
        e->ev = eEvent;
        e->len = szLen;
        e->critical_depth = g_mock_rtos.critical_depth;
        if (pvData && szLen && szLen <= sizeof e->data) memcpy(e->data, pvData, szLen);
    }
    return g_stub_publish_ret;
}

bool logging_is_enabled_fast(log_level_t eLevel) { (void)eLevel; return true; }

bool logging_emit(log_level_t eLevel, uint8_t ucModuleId, uint16_t usEventId,
                  const int32_t *pslArgs, uint8_t ucArgc, const char *pstrText)
{
    if (g_stub_log_count < STUB_REC_MAX) {
        stub_log_t *l = &g_stub_logs[g_stub_log_count++];
        memset(l, 0, sizeof *l);
        l->level = (uint8_t)eLevel; l->module = ucModuleId; l->event = usEventId;
        l->argc = ucArgc;
        l->critical_depth = g_mock_rtos.critical_depth;
        for (int i = 0; pslArgs && i < ucArgc && i < LOG_MAX_ARGS; i++) l->args[i] = pslArgs[i];
        snprintf(l->text, sizeof l->text, "%s", pstrText ? pstrText : "");
    }
    return true;
}
