// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the pressure history binding
 * (src/components/pressure_history/src/pressure_history.c on top of the real
 * pressure_ring.c): timestamps, statistics, cursor reads over the 100-sample
 * horizon and the lock discipline. The pure ring itself is covered by
 * test_pressure_ring.c; this file adds the cursor edge cases at the upper
 * end of the sequence range.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "pressure_history.h"
#include "tcheck.h"

static pressure_sample_t s_ast[PRESSURE_HISTORY_CAPACITY + 20];

static void suite_empty(void)
{
    pressure_history_stats_t st;
    memset(&st, 0xEE, sizeof st);
    pressure_history_init();
    pressure_history_stats_get(&st);
    TCHECK(st.next_seq == 1 && st.first_seq_available == 1 && st.count == 0 &&
           st.overwritten == 0 && st.high_watermark == 0, "empty history: next 1, first 1, no samples");
    pressure_history_stats_get(NULL);                      /* must not crash */
    memset(&st, 0xEE, sizeof st);
    TCHECK(pressure_history_read_since(0, s_ast, 10, &st) == 0, "read from an empty history returns 0");
    TCHECK(st.next_seq == 1 && st.count == 0, "stats delivered with an empty read");
    TCHECK(pressure_history_read_since(0, s_ast, 10, NULL) == 0, "stats pointer is optional");
}

static void suite_add_read(void)
{
    pressure_history_stats_t st;
    pressure_history_init();
    g_mock_time_us = 5000000;                              /* uptime 5.000 s */
    for (int i = 0; i < 10; i++) {
        pressure_history_add((uint16_t)(2000 + i), PRESSURE_STATUS_VALID);
        g_mock_time_us += 1000000;
    }
    size_t n = pressure_history_read_since(0, s_ast, 120, &st);
    TCHECK(n == 10, "10 samples stored and read (%u)", (unsigned)n);
    TCHECK(s_ast[0].sequence == 1 && s_ast[9].sequence == 10, "sequence numbers 1..10");
    TCHECK(s_ast[0].timestamp_ms == 5000 && s_ast[9].timestamp_ms == 14000,
           "timestamp is the uptime in ms (%u..%u)", (unsigned)s_ast[0].timestamp_ms,
           (unsigned)s_ast[9].timestamp_ms);
    TCHECK(s_ast[3].pressure_mbar == 2003 && s_ast[3].status == PRESSURE_STATUS_VALID, "value and status stored");
    TCHECK(st.next_seq == 11 && st.first_seq_available == 1 && st.count == 10 &&
           st.high_watermark == 10 && st.overwritten == 0, "statistics after 10 samples");

    /* Cursor reads. */
    n = pressure_history_read_since(7, s_ast, 120, NULL);
    TCHECK(n == 3 && s_ast[0].sequence == 8, "cursor 7 -> samples 8..10");
    n = pressure_history_read_since(0, s_ast, 4, NULL);
    TCHECK(n == 4 && s_ast[3].sequence == 4, "max limits the batch to the OLDEST 4");
    TCHECK(pressure_history_read_since(10, s_ast, 120, NULL) == 0, "cursor at the newest sample -> 0");
    TCHECK(pressure_history_read_since(11, s_ast, 120, NULL) == 0, "cursor beyond the newest sample -> 0");
    TCHECK(pressure_history_read_since(0, NULL, 120, &st) == 0 && st.next_seq == 11,
           "NULL output buffer: 0 samples, stats still filled");
    TCHECK(pressure_history_read_since(0, s_ast, 0, NULL) == 0, "max 0 -> 0");

    /* Error sample: status bits pass through untouched. */
    pressure_history_add(0, PRESSURE_STATUS_SENSOR_ERROR | PRESSURE_STATUS_STALE);
    n = pressure_history_read_since(10, s_ast, 120, NULL);
    TCHECK(n == 1 && s_ast[0].status == (PRESSURE_STATUS_SENSOR_ERROR | PRESSURE_STATUS_STALE) &&
           s_ast[0].pressure_mbar == 0, "error sample stored with its status bits");
}

static void suite_overflow(void)
{
    pressure_history_stats_t st;
    pressure_history_init();
    g_mock_time_us = 0;
    for (unsigned i = 1; i <= PRESSURE_HISTORY_CAPACITY + 30; i++) {
        pressure_history_add((uint16_t)i, PRESSURE_STATUS_VALID);
        g_mock_time_us += PRESSURE_HISTORY_INTERVAL_MS * 1000;
    }
    memset(s_ast, 0, sizeof s_ast);
    size_t n = pressure_history_read_since(0, s_ast, sizeof s_ast / sizeof s_ast[0], &st);
    TCHECK(n == PRESSURE_HISTORY_CAPACITY, "full ring delivers exactly the capacity (%u)", (unsigned)n);
    TCHECK(s_ast[0].sequence == 31 && s_ast[n - 1].sequence == 130, "oldest 30 evicted: 31..130");
    bool bContig = true;
    for (size_t i = 0; i < n; i++)
        if (s_ast[i].sequence != 31 + i || s_ast[i].pressure_mbar != 31 + i) bContig = false;
    TCHECK(bContig, "sequence gap-free and values in place across the wrap");
    TCHECK(st.overwritten == 30 && st.first_seq_available == 31 && st.next_seq == 131 &&
           st.count == PRESSURE_HISTORY_CAPACITY && st.high_watermark == PRESSURE_HISTORY_CAPACITY,
           "statistics report the eviction (overwritten %u, first %u)", (unsigned)st.overwritten,
           (unsigned)st.first_seq_available);

    /* A cursor that fell out of the ring resumes at the oldest sample. */
    n = pressure_history_read_since(5, s_ast, 3, NULL);
    TCHECK(n == 3 && s_ast[0].sequence == 31, "stale cursor resumes at first_seq_available");
    n = pressure_history_read_since(129, s_ast, 10, NULL);
    TCHECK(n == 1 && s_ast[0].sequence == 130 && s_ast[0].timestamp_ms == 129000, "last sample via cursor");

    /* Paging through the whole ring in batches of 32 loses nothing. */
    uint32_t ulCursor = 0; unsigned uTotal = 0; bool bOrder = true;
    for (;;) {
        n = pressure_history_read_since(ulCursor, s_ast, 32, NULL);
        if (n == 0) break;
        if (s_ast[0].sequence != (ulCursor < 30 ? 31 : ulCursor + 1)) bOrder = false;
        ulCursor = s_ast[n - 1].sequence;
        uTotal += (unsigned)n;
    }
    TCHECK(uTotal == PRESSURE_HISTORY_CAPACITY && bOrder && ulCursor == 130, "paged read: %u samples, in order", uTotal);
}

/* Cursors from a previous boot can be any 32-bit value; everything at or
 * above next_seq must read as "nothing new". */
static void suite_cursor_range(void)
{
    static pressure_sample_t astStore[4];
    pressure_sample_t astOut[4];
    pressure_ring_t r;
    pressure_ring_init(&r, astStore, 4);
    for (int i = 0; i < 3; i++) pressure_ring_push(&r, (uint16_t)(100 + i), PRESSURE_STATUS_VALID, 0);

    TCHECK(pressure_ring_read_since(&r, 0, astOut, 4) == 3, "cursor 0 -> all 3");
    TCHECK(pressure_ring_read_since(&r, 2, astOut, 4) == 1 && astOut[0].sequence == 3, "cursor 2 -> sample 3");
    TCHECK(pressure_ring_read_since(&r, 3, astOut, 4) == 0, "cursor == newest -> 0");
    TCHECK(pressure_ring_read_since(&r, 4, astOut, 4) == 0, "cursor == next_seq -> 0");
    TCHECK(pressure_ring_read_since(&r, 0x7FFFFFFFu, astOut, 4) == 0, "cursor 0x7FFFFFFF -> 0");
    TCHECK(pressure_ring_read_since(&r, 0xFFFFFFFEu, astOut, 4) == 0, "cursor 0xFFFFFFFE -> 0");
    size_t n = pressure_ring_read_since(&r, 0xFFFFFFFFu, astOut, 4);
    TCHECK(n == 0, "cursor 0xFFFFFFFF -> 0 (got %u samples)", (unsigned)n);

    /* Same through the binding. */
    pressure_history_init();
    pressure_history_add(1, PRESSURE_STATUS_VALID);
    pressure_history_add(2, PRESSURE_STATUS_VALID);
    n = pressure_history_read_since(0xFFFFFFFFu, s_ast, 10, NULL);
    TCHECK(n == 0, "history: cursor 0xFFFFFFFF -> 0 (got %u samples)", (unsigned)n);
}

int main(void)
{
    mock_rtos_reset();
    suite_empty();
    suite_add_read();
    suite_overflow();
    suite_cursor_range();
    TCHECK(g_mock_rtos.critical_entered > 0 && g_mock_rtos.critical_depth == 0 &&
           g_mock_rtos.critical_unbalanced == 0, "every access took and released the lock");
    return tcheck_summary("test_pressure_history");
}
