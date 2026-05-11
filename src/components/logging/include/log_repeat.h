// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * log_repeat — repeat suppression for the structured log. Pure C, no IDF dependency; the
 * caller injects the time and holds its own lock.
 *
 * Idea: a record that repeats an identical one (same level, module, event,
 * args and text) within LOG_REPEAT_WINDOW_MS is dropped and counted. When the
 * key changes, the window expires or the slot is evicted, ONE summary record
 * ("repeated N x") is emitted for the suppressed run. A small table of
 * LOG_REPEAT_SLOTS keys handles alternating floods (A,B,C,A,B,C,...), which is
 * what the devkit without sensors produces at 15 lines/s.
 *
 * Time-series events (PM_SAMPLE, NET_SAMPLE, PM_EVENT) are exempt: identical
 * consecutive samples are legitimate data for the server-side graphs.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOG_REPEAT_SLOTS      4u
#define LOG_REPEAT_WINDOW_MS  60000u

typedef struct {
    bool     used;
    uint8_t  level;
    uint8_t  module;
    uint16_t event;
    uint32_t hash;          /* FNV-1a over args + text */
    uint32_t first_ms;      /* start of the current window */
    uint32_t last_ms;       /* last arrival (LRU for eviction) */
    uint32_t suppressed;    /* dropped since first_ms */
    char     text[32];      /* head of the original text, for the summary */
} log_repeat_slot_t;

typedef struct {
    log_repeat_slot_t slot[LOG_REPEAT_SLOTS];
} log_repeat_t;

/* Summary of a suppressed run the caller must emit BEFORE the current record. */
typedef struct {
    bool     pending;
    uint8_t  level;
    uint8_t  module;
    uint16_t event;
    uint32_t count;         /* records dropped */
    uint32_t span_ms;       /* first .. last arrival of the run */
    char     text[32];
} log_repeat_summary_t;

void log_repeat_init(log_repeat_t *r);

/* true = the record is exempt from suppression (time series). */
bool log_repeat_exempt(uint16_t event);

/* Classify one record. Returns true when it must be emitted, false when it
 * is a suppressed repeat. `summary->pending` is set when a previous run has
 * to be flushed first (independent of the return value). */
bool log_repeat_check(log_repeat_t *r, uint32_t now_ms, uint8_t level, uint8_t module,
                      uint16_t event, const int32_t *args, uint8_t argc,
                      const char *text, log_repeat_summary_t *summary);

/* Flush every slot with a suppressed run older than the window (periodic
 * housekeeping, e.g. once per monitor cycle). Returns true and fills
 * `summary` for ONE slot per call; call again until it returns false. */
bool log_repeat_flush_expired(log_repeat_t *r, uint32_t now_ms, log_repeat_summary_t *summary);

/* Same, but for EVERY slot with a suppressed run regardless of the window
 * (before a reboot nothing would ever flush them). */
bool log_repeat_flush_all(log_repeat_t *r, uint32_t now_ms, log_repeat_summary_t *summary);
