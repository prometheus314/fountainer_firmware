// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test log_repeat.c (pure): the first message passes, repeats within
 * the 60 s window are suppressed, window expiry yields exactly ONE summary
 * with a count, a change of the key (text, args, level, module, event) is
 * detected, alternating floods (A,B,C) are suppressed with 4 slots, LRU
 * eviction flushes the summary, time-series events are exempt, periodic
 * flush.
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "log_repeat.h"
#include "logging.h"

static log_repeat_t r;
static log_repeat_summary_t sum;

static int chk(uint32_t t, uint8_t lvl, uint8_t mod, uint16_t ev, const char *txt)
{
    return log_repeat_check(&r, t, lvl, mod, ev, NULL, 0, txt, &sum);
}

static void suite_basic(void)
{
    log_repeat_init(&r);
    TCHECK(chk(1000, 2, 7, 1, "ADS1115 read error"), "first message passes");
    TCHECK(!sum.pending, "no summary");
    for (int i = 0; i < 299; i++)
        TCHECK(!chk(1200 + i * 200, 2, 7, 1, "ADS1115 read error") || 0, "repeat %d suppressed", i);
    TCHECK(!sum.pending, "no summary during the window");
    /* window (60 s from the first message) expired -> passes + summary(299) */
    TCHECK(chk(1000 + 60000, 2, 7, 1, "ADS1115 read error"), "passes again after the window");
    TCHECK(sum.pending && sum.count == 299, "summary 299 (is %u)", (unsigned)sum.count);
    TCHECK(sum.span_ms == 1200 + 298 * 200 - 1000, "span %u ms", (unsigned)sum.span_ms);
    TCHECK(!strncmp(sum.text, "ADS1115 read error", 18), "text in summary");
    TCHECK(sum.level == 2 && sum.module == 7 && sum.event == 1, "key in summary");
    /* next repeat: new window, fresh counter */
    TCHECK(!chk(61500, 2, 7, 1, "ADS1115 read error") && !sum.pending, "new window suppresses silently");
}

static void suite_keys(void)
{
    log_repeat_init(&r);
    chk(0, 2, 7, 1, "x");
    TCHECK(chk(10, 3, 7, 1, "x"), "different level = different key");
    TCHECK(chk(20, 2, 8, 1, "x"), "different module");
    TCHECK(chk(30, 2, 7, 2, "x"), "different event");
    TCHECK(!chk(40, 2, 7, 1, "x"), "same key still suppressed");
    int32_t a1[2] = { 1, 2 }, a2[2] = { 1, 3 };
    log_repeat_init(&r);
    TCHECK(log_repeat_check(&r, 0, 2, 7, 1, a1, 2, "y", &sum), "first with args");
    TCHECK(!log_repeat_check(&r, 1, 2, 7, 1, a1, 2, "y", &sum), "same args suppressed");
    TCHECK(log_repeat_check(&r, 2, 2, 7, 1, a2, 2, "y", &sum), "different args pass");
    TCHECK(log_repeat_check(&r, 3, 2, 7, 1, a1, 1, "y", &sum), "different arg count passes");
}

static void suite_alternating_and_lru(void)
{
    log_repeat_init(&r);
    const char *t[3] = { "A", "B", "C" };
    int passed = 0;
    for (int i = 0; i < 300; i++) passed += chk(i * 66, 2, 7, 1, t[i % 3]) ? 1 : 0;
    TCHECK(passed == 3, "A,B,C flood: only 3 of 300 pass (%d)", passed);
    /* 4th and 5th key: D takes the free slot, E evicts the LRU (A) */
    TCHECK(chk(20000, 2, 7, 1, "D") && !sum.pending, "D takes the free slot");
    TCHECK(chk(20001, 2, 7, 1, "E"), "E passes");
    TCHECK(sum.pending && sum.text[0] == 'A' && sum.count == 99, "LRU A evicted -> summary 99 (%u)", (unsigned)sum.count);
    TCHECK(chk(20002, 2, 7, 1, "A"), "A is a first message again after eviction");
    TCHECK(sum.pending && sum.text[0] == 'B', "B evicted as LRU");
}

static void suite_exempt_and_flush(void)
{
    log_repeat_init(&r);
    int32_t a[2] = { 5, 5 };
    for (int i = 0; i < 10; i++)
        TCHECK(log_repeat_check(&r, i, 4, 3, LOG_EVT_PM_SAMPLE, a, 2, "sample", &sum), "PM_SAMPLE %d never suppressed", i);
    TCHECK(log_repeat_check(&r, 0, 3, 2, LOG_EVT_NET_SAMPLE, a, 2, NULL, &sum) &&
           log_repeat_check(&r, 1, 3, 2, LOG_EVT_NET_SAMPLE, a, 2, NULL, &sum), "NET_SAMPLE exempt");
    TCHECK(log_repeat_exempt(LOG_EVT_PM_EVENT) && !log_repeat_exempt(LOG_EVT_TEXT), "exempt list");

    log_repeat_init(&r);
    chk(0, 2, 7, 1, "F");
    for (int i = 1; i <= 5; i++) chk(i, 2, 7, 1, "F");
    TCHECK(!log_repeat_flush_expired(&r, 59999, &sum), "nothing to flush before expiry");
    TCHECK(log_repeat_flush_expired(&r, 60000, &sum) && sum.count == 5 && sum.text[0] == 'F', "flush yields summary 5");
    TCHECK(!log_repeat_flush_expired(&r, 60000, &sum), "second flush empty");
    TCHECK(!chk(60001, 2, 7, 1, "F") && !sum.pending, "after flush: slot alive, repeat suppressed silently");

    /* pre-reboot: flush_all closes open runs WITHOUT the window condition */
    log_repeat_init(&r);
    chk(0, 2, 7, 1, "A"); for (int i = 1; i <= 3; i++) chk(i, 2, 7, 1, "A");
    chk(0, 3, 7, 1, "B"); for (int i = 1; i <= 7; i++) chk(i, 3, 7, 1, "B");
    chk(0, 2, 7, 2, "C");                              /* no run: nothing to flush */
    TCHECK(!log_repeat_flush_expired(&r, 100, &sum), "expired: nothing inside the window");
    TCHECK(log_repeat_flush_all(&r, 100, &sum) && sum.count == 3 && sum.text[0] == 'A', "flush_all: run A (3)");
    TCHECK(log_repeat_flush_all(&r, 100, &sum) && sum.count == 7 && sum.text[0] == 'B', "flush_all: run B (7)");
    TCHECK(!log_repeat_flush_all(&r, 100, &sum) && !sum.pending, "flush_all: empty afterwards (C without a run)");
    TCHECK(!chk(101, 2, 7, 1, "A") && !sum.pending, "after flush_all: repeat counted silently again");
}

int main(void)
{
    suite_basic();
    suite_keys();
    suite_alternating_and_lru();
    suite_exempt_and_flush();
    return tcheck_summary("test_log_repeat");
}
