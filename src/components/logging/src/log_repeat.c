// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * log_repeat — see log_repeat.h.
 */
#include "log_repeat.h"

#include <string.h>

#include "logging.h"   /* LOG_EVT_* for the exemption list */

/* fnv1a — 32-bit FNV-1a over a byte range, continued from `h`.
 * Called by: key_hash
 */
static uint32_t fnv1a(uint32_t h, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

/* key_hash — hash of args + text (level/module/event are compared directly).
 * Called by: log_repeat_check
 */
static uint32_t key_hash(const int32_t *args, uint8_t argc, const char *text)
{
    uint32_t h = 2166136261u;
    if (args && argc) h = fnv1a(h, args, (size_t)argc * sizeof(int32_t));
    h = fnv1a(h, &argc, 1);
    if (text) h = fnv1a(h, text, strlen(text));
    return h;
}

/* log_repeat_init — clear the slot table (no key remembered, nothing suppressed).
 *
 * A zero-initialised log_repeat_t is already valid; logging_core.c relies on
 * that for its static instance and never calls this.
 * Called by: host test
 */
void log_repeat_init(log_repeat_t *r) { memset(r, 0, sizeof *r); }

/* log_repeat_exempt — time-series records are never suppressed.
 * Called by: log_repeat_check (and the host test)
 */
bool log_repeat_exempt(uint16_t event)
{
    return event == LOG_EVT_PM_SAMPLE || event == LOG_EVT_NET_SAMPLE ||
           event == LOG_EVT_PM_EVENT;
}

/* fill_summary — describe a slot's suppressed run and reset the run.
 * Called by: log_repeat_check, log_repeat_flush_expired
 */
static void fill_summary(log_repeat_slot_t *s, log_repeat_summary_t *out)
{
    out->pending = true;
    out->level   = s->level;
    out->module  = s->module;
    out->event   = s->event;
    out->count   = s->suppressed;
    out->span_ms = s->last_ms - s->first_ms;
    memcpy(out->text, s->text, sizeof out->text);
    s->suppressed = 0;
}

/* log_repeat_check — see header.
 *
 * Slot found + inside window: suppress (count++). Slot found + window
 * expired: flush its run as summary (if any), restart the window, pass.
 * Not found: take a free slot, else evict the LRU slot (flushing its run),
 * pass. The first occurrence of anything always passes.
 * Called by: logging_emit (under the ring spinlock)
 * Calls: key_hash, fill_summary
 */
bool log_repeat_check(log_repeat_t *r, uint32_t now_ms, uint8_t level, uint8_t module,
                      uint16_t event, const int32_t *args, uint8_t argc,
                      const char *text, log_repeat_summary_t *summary)
{
    summary->pending = false;
    if (log_repeat_exempt(event)) return true;

    uint32_t h = key_hash(args, argc, text);
    log_repeat_slot_t *hit = NULL, *free_slot = NULL, *lru = NULL;
    for (unsigned i = 0; i < LOG_REPEAT_SLOTS; i++) {
        log_repeat_slot_t *s = &r->slot[i];
        if (!s->used) { if (!free_slot) free_slot = s; continue; }
        if (s->level == level && s->module == module && s->event == event && s->hash == h) {
            hit = s;
            break;
        }
        if (!lru || (int32_t)(s->last_ms - lru->last_ms) < 0) lru = s;
    }

    if (hit) {
        if (now_ms - hit->first_ms < LOG_REPEAT_WINDOW_MS) {
            hit->suppressed++;
            hit->last_ms = now_ms;
            return false;
        }
        if (hit->suppressed) fill_summary(hit, summary);
        hit->first_ms = hit->last_ms = now_ms;
        return true;
    }

    log_repeat_slot_t *s = free_slot ? free_slot : lru;
    if (s->used && s->suppressed) fill_summary(s, summary);
    s->used    = true;
    s->level   = level;
    s->module  = module;
    s->event   = event;
    s->hash    = h;
    s->first_ms = s->last_ms = now_ms;
    s->suppressed = 0;
    memset(s->text, 0, sizeof s->text);
    if (text) strncpy(s->text, text, sizeof s->text - 1);
    return true;
}

/* flush_slots — summary of ONE slot with a suppressed run (expired only, or any).
 * Called by: log_repeat_flush_expired, log_repeat_flush_all
 * Calls: fill_summary
 */
static bool flush_slots(log_repeat_t *r, uint32_t now_ms, bool all,
                        log_repeat_summary_t *summary)
{
    summary->pending = false;
    for (unsigned i = 0; i < LOG_REPEAT_SLOTS; i++) {
        log_repeat_slot_t *s = &r->slot[i];
        if (!s->used || !s->suppressed) continue;
        if (!all && now_ms - s->first_ms < LOG_REPEAT_WINDOW_MS) continue;
        fill_summary(s, summary);
        s->first_ms = s->last_ms = now_ms;   /* run closed; a next repeat starts fresh */
        return true;
    }
    return false;
}

/* log_repeat_flush_expired — see header.
 * Called by: flush_repeats (logging_core.c, via logging_housekeeping)
 */
bool log_repeat_flush_expired(log_repeat_t *r, uint32_t now_ms, log_repeat_summary_t *summary)
{
    return flush_slots(r, now_ms, false, summary);
}

/* log_repeat_flush_all — see header (pre-reboot: no window condition).
 * Called by: flush_repeats (logging_core.c, via logging_flush)
 */
bool log_repeat_flush_all(log_repeat_t *r, uint32_t now_ms, log_repeat_summary_t *summary)
{
    return flush_slots(r, now_ms, true, summary);
}
