// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the logging bridges (src/components/logging/src/
 * logging_bridge.c) with the real event manager and the real logging core:
 * system events must arrive as structured records with decoded payloads,
 * and ESP-IDF warning/error lines must be mirrored into the ring through
 * the esp_log vprintf hook.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "event_manager.h"
#include "logging.h"
#include "tcheck.h"

static log_record_t s_ast[64];
static TaskHandle_t s_hEvt;

/* Publish one event, dispatch it, return the records it produced. */
static size_t fire(system_event_t ev, const void *pv, size_t n)
{
    log_stats_t st;
    logging_stats_get(&st);
    uint32_t ulCursor = st.ulNextSeq - 1;
    g_mock_time_us += 61 * 1000000LL;          /* never inside a repeat window */
    TCHECK(event_manager_publish(ev, pv, n) == ESP_OK, "publish event %d", (int)ev);
    mock_task_run(s_hEvt);
    return logging_read_since(ulCursor, LOG_LEVEL_OFF, s_ast, 64, NULL);
}

/* Records produced by one mirrored console line. */
static char s_acConsole[256];
static int  s_iConsoleCalls;
static int console_vprintf(const char *fmt, va_list ap)
{
    s_iConsoleCalls++;
    return vsnprintf(s_acConsole, sizeof s_acConsole, fmt, ap);
}
static uint32_t cursor(void) { log_stats_t st; logging_stats_get(&st); return st.ulNextSeq - 1; }

static void suite_events(void)
{
    size_t n;

    /* One-byte payloads. */
    uint8_t ucReason = 3;
    n = fire(EVT_SYSTEM_BOOT, &ucReason, 1);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_BOOT && s_ast[0].ucLevel == LOG_LEVEL_INFO &&
           s_ast[0].ucModuleId == LOG_MOD_SYSTEM && s_ast[0].ucArgc == 1 && s_ast[0].aslArgs[0] == 3 &&
           strcmp(s_ast[0].strText, "boot") == 0, "SYSTEM_BOOT -> LOG_EVT_BOOT with the reset reason");
    uint8_t ucFault = 0xFE;
    n = fire(EVT_PUMP_FAULT, &ucFault, 1);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_PUMP_FAULT && s_ast[0].ucLevel == LOG_LEVEL_ERROR &&
           s_ast[0].ucModuleId == LOG_MOD_PUMP && s_ast[0].aslArgs[0] == 254,
           "PUMP_FAULT: fault code decoded as unsigned byte (%d)", (int)s_ast[0].aslArgs[0]);
    n = fire(EVT_WLAN_DISCONNECTED, NULL, 0);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_WLAN_DISCONNECTED && s_ast[0].ucLevel == LOG_LEVEL_WARN &&
           s_ast[0].ucArgc == 0, "WLAN_DISCONNECTED without payload: record without args");

    /* 32-bit payloads. */
    uint32_t ulIp = 0xC0A8010Cu;
    n = fire(EVT_WLAN_CONNECTED, &ulIp, sizeof ulIp);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_WLAN_CONNECTED && s_ast[0].ucModuleId == LOG_MOD_WLAN &&
           s_ast[0].ucArgc == 1 && (uint32_t)s_ast[0].aslArgs[0] == 0xC0A8010Cu, "WLAN_CONNECTED: ip as arg");
    n = fire(EVT_WLAN_CONNECTED, &ulIp, 2);
    TCHECK(n == 1 && s_ast[0].ucArgc == 0, "short payload is not decoded (no read beyond it)");
    uint32_t ulHeap = 4096;
    n = fire(EVT_LOW_MEMORY, &ulHeap, sizeof ulHeap);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_LOW_MEMORY && s_ast[0].aslArgs[0] == 4096, "LOW_MEMORY: bytes");

    /* Struct payloads. */
    evt_pump_state_t stPump = { .ucOld = 2, .ucNew = 6 };
    n = fire(EVT_PUMP_STATE_CHANGED, &stPump, sizeof stPump);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_PUMP_STATE && s_ast[0].ucArgc == 2 &&
           s_ast[0].aslArgs[0] == 2 && s_ast[0].aslArgs[1] == 6, "PUMP_STATE_CHANGED: old/new");
    evt_ota_failed_t stOta = { .ucPhase = 4, .slEspErr = -1 };
    n = fire(EVT_OTA_FAILED, &stOta, sizeof stOta);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_OTA_FAILED && s_ast[0].ucLevel == LOG_LEVEL_ERROR &&
           s_ast[0].ucArgc == 2 && s_ast[0].aslArgs[0] == 4 && s_ast[0].aslArgs[1] == -1,
           "OTA_FAILED: phase + esp_err");
    n = fire(EVT_OTA_FAILED, &stOta, 1);
    TCHECK(n == 1 && s_ast[0].ucArgc == 0, "truncated struct payload is not decoded");
    evt_task_info_t stTask = { .ucTaskId = 2, .slReason = 731 };
    n = fire(EVT_TASK_CYCLE_OVERRUN, &stTask, sizeof stTask);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_TASK_CYCLE_OVERRUN && s_ast[0].ucModuleId == LOG_MOD_TASK &&
           s_ast[0].ucLevel == LOG_LEVEL_WARN && s_ast[0].aslArgs[0] == 2 && s_ast[0].aslArgs[1] == 731,
           "TASK_CYCLE_OVERRUN: task id + runtime");
    n = fire(EVT_TASK_STACK_LOW, &stTask, sizeof stTask);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_TASK_STACK_LOW, "TASK_STACK_LOW bridged");
    n = fire(EVT_TASK_STOPPED, &stTask, sizeof stTask);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_TASK_STOPPED && s_ast[0].ucLevel == LOG_LEVEL_INFO,
           "TASK_STOPPED bridged at INFO");

    /* Text payloads: OTA version string, not NUL-terminated on the bus. */
    n = fire(EVT_OTA_STARTED, "4.45.0", 6);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_OTA_STARTED && strcmp(s_ast[0].strText, "4.45.0") == 0,
           "OTA_STARTED: version as text (%s)", s_ast[0].strText);
    char acLong[EVENT_MANAGER_MAX_PAYLOAD_SIZE];
    memset(acLong, 'v', sizeof acLong);
    n = fire(EVT_OTA_APPLIED, acLong, sizeof acLong);
    TCHECK(n == 1 && strlen(s_ast[0].strText) == LOG_MAX_TEXT - 1, "64 unterminated bytes are cut to the text size");
    n = fire(EVT_OTA_STARTED, NULL, 0);
    TCHECK(n == 1 && s_ast[0].strText[0] == '\0', "OTA_STARTED without payload: empty text");

    /* Events without payload decoding keep their fixed text. */
    n = fire(EVT_SESSION_READY, NULL, 0);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_SESSION_READY && strcmp(s_ast[0].strText, "session ready") == 0,
           "SESSION_READY: fixed text");
    n = fire(EVT_SESSION_LOST, NULL, 0);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_SESSION_LOST && s_ast[0].ucLevel == LOG_LEVEL_WARN,
           "SESSION_LOST at WARN");
    n = fire(EVT_OTA_REJECTED_UNSIGNED, NULL, 0);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_OTA_REJECTED_UNSIGNED && s_ast[0].ucLevel == LOG_LEVEL_ERROR,
           "OTA_REJECTED_UNSIGNED at ERROR");

    /* Level gate: DEBUG-mapped events only with the runtime level raised. */
    n = fire(EVT_TASK_STARTED, &stTask, sizeof stTask);
    TCHECK(n == 0, "TASK_STARTED (DEBUG) is gated at the default level");
    uint8_t ucCount = 5;
    n = fire(EVT_DP_WRITTEN, &ucCount, 1);
    TCHECK(n == 0, "DP_WRITTEN (DEBUG) is gated at the default level");
    logging_set_runtime_level(LOG_LEVEL_DEBUG);
    n = fire(EVT_TASK_STARTED, &stTask, sizeof stTask);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_TASK_STARTED && s_ast[0].ucLevel == LOG_LEVEL_DEBUG,
           "TASK_STARTED stored at runtime level DEBUG");
    n = fire(EVT_DP_WRITTEN, &ucCount, 1);
    TCHECK(n == 1 && s_ast[0].usEventId == LOG_EVT_DP_WRITTEN && s_ast[0].aslArgs[0] == 5, "DP_WRITTEN: count");
    logging_set_runtime_level(LOG_LEVEL_INFO);

    /* Not in the bridge table: watchdog events have their own records. */
    n = fire(EVT_WD_TIMEOUT, &stTask, sizeof stTask);
    TCHECK(n == 0, "events outside the bridge table produce no record");
    n = fire(EVT_MONITOR_TICK, NULL, 0);
    TCHECK(n == 0, "MONITOR_TICK produces no record");

    logging_set_enabled(false);
    n = fire(EVT_SESSION_LOST, NULL, 0);
    logging_set_enabled(true);
    TCHECK(n == 0, "nothing bridged while logging is disabled");
}

static void suite_esp_log(void)
{
    uint32_t c;
    size_t n;

    c = cursor();
    s_iConsoleCalls = 0;
    mock_esp_log_write("E (%u) %s: connection reset by peer, errno=%d\n", 12345u, "esp-tls", 104);
    n = logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL);
    TCHECK(s_iConsoleCalls == 1 && strstr(s_acConsole, "E (12345) esp-tls: connection reset") != NULL,
           "console output is kept (chained vprintf)");
    TCHECK(n == 1 && s_ast[0].ucLevel == LOG_LEVEL_ERROR && s_ast[0].ucModuleId == LOG_MOD_IDF &&
           s_ast[0].usEventId == LOG_EVT_IDF_LINE && s_ast[0].ucArgc == 0, "error line captured as IDF_LINE/ERROR");
    TCHECK(n == 1 && strcmp(s_ast[0].strText, "esp-tls: connection reset by peer, errno=104") == 0,
           "lead-in and newline stripped (%s)", s_ast[0].strText);

    c = cursor();
    mock_esp_log_write("W (%u) wifi: %s\r\n", 77u, "beacon timeout");
    n = logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL);
    TCHECK(n == 1 && s_ast[0].ucLevel == LOG_LEVEL_WARN && strcmp(s_ast[0].strText, "wifi: beacon timeout") == 0,
           "warning line captured, CR LF stripped (%s)", s_ast[0].strText);

    c = cursor();
    s_iConsoleCalls = 0;
    mock_esp_log_write("I (%u) wifi: connected\n", 78u);
    mock_esp_log_write("D (%u) wifi: scan\n", 79u);
    mock_esp_log_write("plain text without level\n");
    TCHECK(logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL) == 0, "I/D lines and plain text are not captured");
    TCHECK(s_iConsoleCalls == 3, "...but still reach the console");

    /* A long line: the message survives up to the record text size. */
    c = cursor();
    mock_esp_log_write("E (%u) transport_base: %s\n", 4242u,
                       "this is a rather long diagnostic message that exceeds the record text by far");
    n = logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL);
    TCHECK(n == 1 && strlen(s_ast[0].strText) == LOG_MAX_TEXT - 1 &&
           strncmp(s_ast[0].strText, "transport_base: this is a rather long", 37) == 0,
           "long line: 47 chars of the MESSAGE are kept (%s)", s_ast[0].strText);

    /* Lines that are empty after stripping are dropped. */
    c = cursor();
    mock_esp_log_write("E (%u) \n", 1u);
    TCHECK(logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL) == 0, "empty message is not stored");

    /* A line without the usual lead-in is stored whole. */
    c = cursor();
    mock_esp_log_write("W no lead-in here\n");
    n = logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL);
    TCHECK(n == 1 && strcmp(s_ast[0].strText, "W no lead-in here") == 0, "line without \") \" stored unstripped");

    /* Gates apply to captured lines as well. */
    c = cursor();
    logging_set_runtime_level(LOG_LEVEL_ERROR);
    mock_esp_log_write("W (%u) wifi: gated\n", 80u);
    logging_set_runtime_level(LOG_LEVEL_INFO);
    TCHECK(logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL) == 0, "warning line gated at runtime level ERROR");

    /* A repeated line is suppressed like any other record. */
    c = cursor();
    g_mock_time_us += 61 * 1000000LL;
    for (int i = 0; i < 5; i++) mock_esp_log_write("E (%u) i2c: bus busy\n", 90u + (unsigned)i);
    TCHECK(logging_read_since(c, LOG_LEVEL_OFF, s_ast, 64, NULL) == 1,
           "identical messages with changing timestamps are stored once");
}

int main(void)
{
    mock_rtos_reset();
    mock_part_reset(false, 0, 0x40, "logstore");
    logging_init_early();
    TCHECK(event_manager_init() == ESP_OK && event_manager_start() == ESP_OK, "event manager up");
    s_hEvt = mock_task_find("event_mgr");
    logging_bridge_subscribe_events();

    TCHECK(esp_log_set_vprintf(console_vprintf) == NULL, "test console installed");
    logging_bridge_hook_esp_log();
    vprintf_like_t pfnHook = esp_log_set_vprintf(NULL);      /* peek ... */
    esp_log_set_vprintf(pfnHook);                            /* ... and put it back */
    TCHECK(pfnHook != NULL && pfnHook != console_vprintf, "bridge installed its own vprintf");

    if (s_hEvt) {
        suite_events();
        suite_esp_log();
    }
    TCHECK(event_manager_drops_get() == 0, "no event dropped");
    TCHECK(g_mock_rtos.critical_depth == 0 && g_mock_rtos.mutex_deadlocks == 0, "locks balanced");
    return tcheck_summary("test_logging_bridge");
}
