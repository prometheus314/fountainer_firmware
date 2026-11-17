// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Recording stand-ins for event_manager_publish() and logging_emit(), for
 * tests of components that only PRODUCE events and log records
 * (task_manager, app_watchdog). Not linked together with the real
 * event_manager.c / logging_core.c.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "event_manager.h"
#include "logging.h"

#define STUB_REC_MAX 64

typedef struct {
    system_event_t ev;
    size_t         len;
    uint8_t        data[EVENT_MANAGER_MAX_PAYLOAD_SIZE];
    int            critical_depth;      /* portMUX nesting at publish time */
} stub_event_t;

typedef struct {
    uint8_t  level, module, argc;
    uint16_t event;
    int32_t  args[LOG_MAX_ARGS];
    char     text[LOG_MAX_TEXT];
    int      critical_depth;
} stub_log_t;

extern stub_event_t g_stub_events[STUB_REC_MAX];
extern int          g_stub_event_count;
extern esp_err_t    g_stub_publish_ret;     /* result of event_manager_publish */
extern stub_log_t   g_stub_logs[STUB_REC_MAX];
extern int          g_stub_log_count;

void stub_rec_clear(void);
/* Number of recorded events / log records of one kind. */
int  stub_event_n(system_event_t ev);
int  stub_log_n(uint16_t event);
/* Last recorded event / log record of one kind (NULL if none). */
const stub_event_t *stub_event_last(system_event_t ev);
const stub_log_t   *stub_log_last(uint16_t event);
