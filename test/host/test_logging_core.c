// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the logging core (src/components/logging/src/logging_core.c
 * with the real log_ring.c, log_repeat.c and logging_flash.c; no logstore
 * partition, so the flash tier stays inactive).
 *
 * Covers: boot id, level/enable gates, record round trip (args, text
 * truncation, argc clamp), cursor reads with level filter and batch limit,
 * statistics, ring overflow accounting, clear, repeat suppression with
 * housekeeping/flush summaries and the exemption of time-series events.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "logging.h"
#include "tcheck.h"

static log_record_t s_ast[1200];
static uint32_t s_ulUnique;             /* makes records distinct (no repeat suppression) */

/* Emit a record nobody has seen before. */
static bool emit_unique(log_level_t eLevel, const char *pcText)
{
    int32_t a[2] = { (int32_t)++s_ulUnique, 0 };
    return logging_emit(eLevel, LOG_MOD_APP, LOG_EVT_TEXT, a, 2, pcText);
}
static size_t read_all(uint32_t ulSince) { return logging_read_since(ulSince, LOG_LEVEL_OFF, s_ast, 1200, NULL); }

static void suite_boot_id(void)
{
    log_stats_t st;
    g_mock_random = 0;
    logging_init_early();
    logging_stats_get(&st);
    TCHECK(st.ulBootId == 1, "random 0 is mapped to boot id 1 (0 means unknown)");
    g_mock_random = 0xCAFE0001u;
    logging_init_early();
    memset(&st, 0xEE, sizeof st);
    logging_stats_get(&st);
    TCHECK(st.ulBootId == 0xCAFE0001u, "boot id is the random value");
    TCHECK(st.ulNextSeq == 1 && st.ulFirstSeqAvailable == 1 && st.ulDropped == 0, "empty ring: next 1, first 1");
    logging_stats_get(NULL);
    TCHECK(read_all(0) == 0, "nothing to read from an empty ring");
}

static void suite_gates(void)
{
    TCHECK(logging_is_enabled_fast(LOG_LEVEL_ERROR) && logging_is_enabled_fast(LOG_LEVEL_INFO),
           "default: ERROR..INFO enabled");
    TCHECK(!logging_is_enabled_fast(LOG_LEVEL_DEBUG) && !logging_is_enabled_fast(LOG_LEVEL_TRACE),
           "default: DEBUG/TRACE gated");
    TCHECK(!logging_is_enabled_fast(LOG_LEVEL_OFF), "level OFF is never enabled");
    TCHECK(!emit_unique(LOG_LEVEL_DEBUG, "dbg") && read_all(0) == 0, "gated record is not stored");
    TCHECK(!emit_unique(LOG_LEVEL_OFF, "off"), "a record with level OFF is refused");

    logging_set_runtime_level(LOG_LEVEL_TRACE);
    TCHECK(logging_is_enabled_fast(LOG_LEVEL_TRACE), "runtime level TRACE opens everything");
    logging_set_runtime_level((log_level_t)200);
    TCHECK(logging_is_enabled_fast(LOG_LEVEL_TRACE), "out-of-range level is clamped to TRACE");
    logging_set_runtime_level(LOG_LEVEL_ERROR);
    TCHECK(logging_is_enabled_fast(LOG_LEVEL_ERROR) && !logging_is_enabled_fast(LOG_LEVEL_WARN),
           "runtime level ERROR gates WARN");
    logging_set_runtime_level(LOG_LEVEL_OFF);
    TCHECK(!logging_is_enabled_fast(LOG_LEVEL_ERROR), "runtime level OFF gates everything");
    logging_set_runtime_level(LOG_LEVEL_INFO);

    logging_set_enabled(false);
    TCHECK(!logging_is_enabled_fast(LOG_LEVEL_ERROR) && !emit_unique(LOG_LEVEL_ERROR, "x"),
           "disabled logging stores nothing");
    logging_set_enabled(true);
    TCHECK(read_all(0) == 0, "ring still empty after the gated attempts");
}

static void suite_roundtrip(void)
{
    log_stats_t st;
    g_mock_time_us = 12345678;
    int32_t a4[4] = { -1, 2, INT32_MAX, INT32_MIN };
    TCHECK(logging_emit(LOG_LEVEL_WARN, LOG_MOD_PUMP, LOG_EVT_PUMP_FAULT, a4, 4, "fault"), "emit with 4 args");
    g_mock_time_us += 1000;
    TCHECK(logging_emit(LOG_LEVEL_INFO, LOG_MOD_WLAN, LOG_EVT_SESSION_READY, NULL, 0, NULL), "emit without args/text");
    char acLong[100];
    memset(acLong, 'L', sizeof acLong); acLong[sizeof acLong - 1] = '\0';
    TCHECK(logging_emit(LOG_LEVEL_ERROR, LOG_MOD_SYSTEM, LOG_EVT_FATAL, NULL, 0, acLong), "emit with a 99-char text");
    int32_t a9[9] = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    TCHECK(logging_emit(LOG_LEVEL_INFO, LOG_MOD_APP, LOG_EVT_TEXT, a9, 9, "many"), "emit with argc 9");

    size_t n = logging_read_since(0, LOG_LEVEL_OFF, s_ast, 1200, &st);
    TCHECK(n == 4, "4 records stored (%u)", (unsigned)n);
    const log_record_t *r = &s_ast[0];
    TCHECK(r->ulSeq == 1 && r->ulBootId == 0xCAFE0001u && r->ulUptimeMs == 12345, "seq 1, boot id, uptime ms");
    TCHECK(r->ucLevel == LOG_LEVEL_WARN && r->ucModuleId == LOG_MOD_PUMP && r->usEventId == LOG_EVT_PUMP_FAULT,
           "level / module / event");
    TCHECK(r->ucArgc == 4 && memcmp(r->aslArgs, a4, sizeof a4) == 0 && strcmp(r->strText, "fault") == 0,
           "4 args incl. INT32 limits and the text");
    r = &s_ast[1];
    TCHECK(r->ulSeq == 2 && r->ucArgc == 0 && r->strText[0] == '\0' && r->ulUptimeMs == 12346,
           "record without args and text");
    TCHECK(r->aslArgs[0] == 0 && r->aslArgs[3] == 0, "unused args are zero in the copy");
    r = &s_ast[2];
    TCHECK(strlen(r->strText) == LOG_MAX_TEXT - 1 && r->strText[0] == 'L', "text truncated to 47 chars");
    r = &s_ast[3];
    TCHECK(r->ucArgc == LOG_MAX_ARGS && r->aslArgs[3] == 4, "argc clamped to 4");
    TCHECK(st.ulNextSeq == 5 && st.ulFirstSeqAvailable == 1 && st.ulDropped == 0, "stats with the read");

    /* Cursor, batch limit, level filter. */
    n = logging_read_since(2, LOG_LEVEL_OFF, s_ast, 1200, NULL);
    TCHECK(n == 2 && s_ast[0].ulSeq == 3, "cursor 2 -> records 3..4");
    n = logging_read_since(0, LOG_LEVEL_OFF, s_ast, 3, NULL);
    TCHECK(n == 3 && s_ast[2].ulSeq == 3, "batch limit keeps the oldest 3");
    TCHECK(logging_read_since(4, LOG_LEVEL_OFF, s_ast, 10, NULL) == 0, "cursor at the newest -> 0");
    TCHECK(logging_read_since(99, LOG_LEVEL_OFF, s_ast, 10, NULL) == 0, "cursor beyond the newest -> 0");
    n = logging_read_since(0, LOG_LEVEL_WARN, s_ast, 1200, NULL);
    TCHECK(n == 2 && s_ast[0].ulSeq == 1 && s_ast[1].ulSeq == 3, "filter WARN: only WARN and ERROR records");
    n = logging_read_since(0, LOG_LEVEL_ERROR, s_ast, 1200, NULL);
    TCHECK(n == 1 && s_ast[0].ucLevel == LOG_LEVEL_ERROR, "filter ERROR");
    n = logging_read_since(0, LOG_LEVEL_WARN, s_ast, 1, NULL);
    TCHECK(n == 1 && s_ast[0].ulSeq == 1, "batch limit counts the records that passed the filter");

    memset(&st, 0, sizeof st);
    TCHECK(logging_read_since(0, LOG_LEVEL_OFF, NULL, 10, &st) == 0 && st.ulNextSeq == 5,
           "NULL buffer: no records, stats filled");
    memset(&st, 0, sizeof st);
    TCHECK(logging_read_since(0, LOG_LEVEL_OFF, s_ast, 0, &st) == 0 && st.ulNextSeq == 5,
           "max 0: no records, stats filled");
}

static void suite_clear_and_overflow(void)
{
    log_stats_t st;
    logging_clear_runtime();
    logging_stats_get(&st);
    TCHECK(read_all(0) == 0 && st.ulNextSeq == 5 && st.ulFirstSeqAvailable == 5,
           "clear empties the ring, the sequence keeps counting");
    TCHECK(emit_unique(LOG_LEVEL_INFO, "after clear") && read_all(0) == 1 && s_ast[0].ulSeq == 5,
           "next record after clear has seq 5");

    /* Push far more than the 16-KiB ring holds. */
    const unsigned uTotal = 2000;
    char acText[LOG_MAX_TEXT];
    for (unsigned i = 0; i < uTotal; i++) {
        snprintf(acText, sizeof acText, "overflow test record %04u ...............", i);
        emit_unique(LOG_LEVEL_INFO, acText);
    }
    size_t n = logging_read_since(0, LOG_LEVEL_OFF, s_ast, 1200, &st);
    TCHECK(st.ulNextSeq == 6 + uTotal, "all records got a sequence number (next %u)", (unsigned)st.ulNextSeq);
    TCHECK(st.ulDropped > 0 && n > 100 && n < uTotal, "old records were evicted (%u kept, %u dropped)",
           (unsigned)n, (unsigned)st.ulDropped);
    TCHECK(st.ulFirstSeqAvailable == st.ulNextSeq - n, "first available seq matches the stored count");
    TCHECK(st.ulDropped == st.ulFirstSeqAvailable - 5, "dropped == evicted since the clear (%u)",
           (unsigned)st.ulDropped);
    bool bContig = (n > 0 && s_ast[0].ulSeq == st.ulFirstSeqAvailable);
    for (size_t i = 1; bContig && i < n; i++) bContig = (s_ast[i].ulSeq == s_ast[i - 1].ulSeq + 1);
    TCHECK(bContig, "stored records are gap-free from first available to newest");
    TCHECK(n > 0 && strstr(s_ast[n - 1].strText, "1999") != NULL, "newest record is the last one emitted");

    /* A stale cursor resumes at the oldest record still stored. */
    size_t m = logging_read_since(3, LOG_LEVEL_OFF, s_ast, 5, NULL);
    TCHECK(m == 5 && s_ast[0].ulSeq == st.ulFirstSeqAvailable, "stale cursor resumes at first available");
    logging_clear_runtime();
}

static void suite_repeat(void)
{
    g_mock_time_us += 120 * 1000000LL;                 /* outside every earlier window */
    int32_t a[1] = { 42 };
    uint32_t ulBase;
    log_stats_t st;
    logging_stats_get(&st);
    ulBase = st.ulNextSeq;

    TCHECK(logging_emit(LOG_LEVEL_WARN, LOG_MOD_APP, LOG_EVT_NVS_SAVE_FAIL, a, 1, "sensor read failed"),
           "first occurrence is stored");
    int iStored = 0;
    for (int i = 0; i < 4; i++) {
        g_mock_time_us += 2 * 1000000LL;
        if (logging_emit(LOG_LEVEL_WARN, LOG_MOD_APP, LOG_EVT_NVS_SAVE_FAIL, a, 1, "sensor read failed")) iStored++;
    }
    TCHECK(iStored == 0, "identical records within the window are suppressed (emit returns false)");
    TCHECK(read_all(0) == 1, "only the first one is in the ring");

    /* Same event with other args is a different record. */
    int32_t b[1] = { 43 };
    TCHECK(logging_emit(LOG_LEVEL_WARN, LOG_MOD_APP, LOG_EVT_NVS_SAVE_FAIL, b, 1, "sensor read failed"),
           "different args are not a repeat");

    /* Housekeeping inside the window does nothing; after it the summary appears. */
    logging_housekeeping();
    TCHECK(read_all(0) == 2, "housekeeping inside the window emits nothing");
    g_mock_time_us += 61 * 1000000LL;
    logging_housekeeping();
    size_t n = read_all(0);
    TCHECK(n == 3, "housekeeping after the window emits one summary (%u records)", (unsigned)n);
    const log_record_t *r = &s_ast[n - 1];
    TCHECK(r->usEventId == LOG_EVT_REPEAT && r->ucLevel == LOG_LEVEL_WARN && r->ucModuleId == LOG_MOD_APP,
           "summary is a LOG_EVT_REPEAT with level/module of the run");
    TCHECK(r->ucArgc == 2 && r->aslArgs[0] == 4 && r->aslArgs[1] == 8, "summary args: 4 dropped over 8 s (%d, %d)",
           (int)r->aslArgs[0], (int)r->aslArgs[1]);
    TCHECK(strcmp(r->strText, "x4: sensor read failed") == 0, "summary text (%s)", r->strText);
    TCHECK(r->ulSeq == ulBase + 2, "summary takes the next sequence number");
    logging_housekeeping();
    TCHECK(read_all(0) == 3, "a run is summarised once");

    /* Forced flush before a reboot: no window condition. */
    g_mock_time_us += 61 * 1000000LL;
    logging_emit(LOG_LEVEL_ERROR, LOG_MOD_OTA, LOG_EVT_OTA_FAILED, NULL, 0, "ota failed");
    logging_emit(LOG_LEVEL_ERROR, LOG_MOD_OTA, LOG_EVT_OTA_FAILED, NULL, 0, "ota failed");
    logging_emit(LOG_LEVEL_ERROR, LOG_MOD_OTA, LOG_EVT_OTA_FAILED, NULL, 0, "ota failed");
    n = read_all(0);
    logging_flush(100);
    size_t n2 = read_all(0);
    TCHECK(n2 == n + 1 && s_ast[n2 - 1].usEventId == LOG_EVT_REPEAT && s_ast[n2 - 1].aslArgs[0] == 2 &&
           s_ast[n2 - 1].ucLevel == LOG_LEVEL_ERROR, "logging_flush summarises open runs at once");
    logging_flush(0);
    TCHECK(read_all(0) == n2, "nothing left to flush");

    /* Time-series events are data: never suppressed. */
    g_mock_time_us += 61 * 1000000LL;
    int32_t s[4] = { 2100, 0, 0x0101, 90 };
    logging_set_runtime_level(LOG_LEVEL_DEBUG);
    int iPass = 0;
    for (int i = 0; i < 5; i++)
        if (logging_emit(LOG_LEVEL_DEBUG, LOG_MOD_PUMP, LOG_EVT_PM_SAMPLE, s, 4, NULL)) iPass++;
    for (int i = 0; i < 3; i++)
        if (logging_emit(LOG_LEVEL_INFO, LOG_MOD_WLAN, LOG_EVT_NET_SAMPLE, s, 4, NULL)) iPass++;
    logging_set_runtime_level(LOG_LEVEL_INFO);
    TCHECK(iPass == 8, "identical PM_SAMPLE / NET_SAMPLE records all pass (%d of 8)", iPass);

    /* More distinct floods than slots: an evicted run is summarised, nothing is lost silently. */
    g_mock_time_us += 61 * 1000000LL;
    logging_flush(0);
    logging_clear_runtime();
    static const char *const apc[5] = { "flood A", "flood B", "flood C", "flood D", "flood E" };
    for (int k = 0; k < 4; k++)
        for (int i = 0; i < 3; i++)
            logging_emit(LOG_LEVEL_WARN, LOG_MOD_APP, LOG_EVT_TEXT, NULL, 0, apc[k]);
    TCHECK(read_all(0) == 4, "four alternating floods: one record each");
    g_mock_time_us += 1000;
    TCHECK(logging_emit(LOG_LEVEL_WARN, LOG_MOD_APP, LOG_EVT_TEXT, NULL, 0, apc[4]), "fifth key passes");
    n = read_all(0);
    TCHECK(n == 6 && s_ast[4].usEventId == LOG_EVT_REPEAT && s_ast[4].aslArgs[0] == 2 &&
           strcmp(s_ast[5].strText, "flood E") == 0,
           "evicted run summarised BEFORE the record that evicted it (%u records)", (unsigned)n);
    logging_flush(0);
    n = read_all(0);
    unsigned uSummaries = 0, uDroppedSum = 0;
    for (size_t i = 0; i < n; i++)
        if (s_ast[i].usEventId == LOG_EVT_REPEAT) { uSummaries++; uDroppedSum += (unsigned)s_ast[i].aslArgs[0]; }
    TCHECK(uSummaries == 4 && uDroppedSum == 8, "every suppressed record is accounted for (%u summaries, %u dropped)",
           uSummaries, uDroppedSum);
}

int main(void)
{
    mock_rtos_reset();
    mock_part_reset(false, 0, 0x40, "logstore");
    suite_boot_id();
    suite_gates();
    suite_roundtrip();
    suite_clear_and_overflow();
    suite_repeat();
    TCHECK(!logging_previous_boot_available(NULL) && logging_flash_dropped_get() == 0,
           "flash tier stayed inactive without a partition");
    TCHECK(g_mock_rtos.critical_depth == 0 && g_mock_rtos.critical_unbalanced == 0, "ring lock balanced");
    return tcheck_summary("test_logging_core");
}
