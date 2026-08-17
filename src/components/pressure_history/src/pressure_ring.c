// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "pressure_ring.h"

#include <string.h>

/* Module overview — pressure_ring.c
 *
 * Fixed-capacity ring of pressure_sample_t with gap-free sequence numbers.
 * PURE C (no ESP-IDF/FreeRTOS/heap/locking) so the host test
 * test/host/test_pressure_ring.c drives it directly; pressure_history.c adds
 * storage, timestamps and the spinlock. Because seqs are contiguous, the
 * sample for a given seq is located arithmetically (O(1)), no scan needed.
 */

/* pressure_ring_init — bind the ring to caller-owned storage, reset counters (seq starts at 1).
 *
 * Called by: pressure_history_init, host test
 */
void pressure_ring_init(pressure_ring_t *r, pressure_sample_t *storage,
                        uint16_t capacity)
{
    memset(r, 0, sizeof(*r));
    r->samples = storage;
    r->capacity = capacity;
    r->next_seq = 1;
}

/* pressure_ring_push — write one sample at head (overwriting the oldest when full).
 *
 * Returns the assigned seq (monotonic, never reused). Tracks count,
 * high_watermark (max simultaneously buffered) and `overwritten` (number of
 * evicted samples — the loss is never silent). Caller provides the lock.
 * Called by: pressure_history_add, host test
 * Related: pressure_ring_read_since (locates samples via seq arithmetic)
 */
uint32_t pressure_ring_push(pressure_ring_t *r, uint16_t pressure_mbar,
                            uint16_t status, uint32_t timestamp_ms)
{
    uint32_t seq = r->next_seq++;
    pressure_sample_t *s = &r->samples[r->head];
    s->sequence      = seq;
    s->timestamp_ms  = timestamp_ms;
    s->pressure_mbar = pressure_mbar;
    s->status        = status;

    r->head = (uint16_t)((r->head + 1u) % r->capacity);
    if (r->count < r->capacity) {
        r->count++;
        if (r->count > r->high_watermark) r->high_watermark = r->count;
    } else {
        r->overwritten++;          /* aeltestes Sample verdraengt (DROP_OLDEST) */
    }
    return seq;
}

/* pressure_ring_read_since — copy up to `max` samples with seq > since_seq, oldest first.
 *
 * Non-destructive. The start seq is max(since_seq + 1, oldest available), so
 * a cursor that fell out of the ring simply resumes at the oldest sample
 * (the gap is visible to the consumer via first_seq/overwritten). Returns 0
 * for an empty ring, a cursor at/after next_seq, or NULL/0 arguments.
 * Called by: pressure_history_read_since, host test
 * Related: pressure_ring_first_seq (same "oldest" formula next_seq - count)
 */
size_t pressure_ring_read_since(const pressure_ring_t *r, uint32_t since_seq,
                                pressure_sample_t *out, size_t max)
{
    if (!out || max == 0 || r->count == 0) return 0;
    /* Cursor at/after the newest sample: nothing to deliver. Checked before
     * the "+ 1" below, which wraps to 0 for since_seq == UINT32_MAX and then
     * handed out the whole ring instead of nothing. */
    if (since_seq >= r->next_seq - 1u) return 0;

    uint32_t first = r->next_seq - r->count;        /* aelteste verfuegbare Seq */
    uint32_t from  = (since_seq + 1u > first) ? since_seq + 1u : first;
    if (from >= r->next_seq) return 0;

    uint32_t avail = r->next_seq - from;
    size_t n = (avail < max) ? avail : max;

    /* Index des Samples mit Seq `from`: aeltestes liegt bei head - count. */
    uint32_t oldest_idx = (uint32_t)(r->head + r->capacity - r->count) % r->capacity;
    uint32_t idx = (oldest_idx + (from - first)) % r->capacity;
    for (size_t i = 0; i < n; i++) {
        out[i] = r->samples[idx];
        idx = (idx + 1u) % r->capacity;
    }
    return n;
}

/* pressure_ring_count / _next_seq / _first_seq / _overwritten / _high_watermark —
 * plain accessors (buffered samples, seq of the NEXT push, oldest stored seq
 * (== next_seq when empty), evicted samples since init, max fill level).
 *
 * Called by: stats_fill_locked (pressure_history.c), host test
 */
uint16_t pressure_ring_count(const pressure_ring_t *r)          { return r->count; }
uint32_t pressure_ring_next_seq(const pressure_ring_t *r)       { return r->next_seq; }
uint32_t pressure_ring_first_seq(const pressure_ring_t *r)      { return r->next_seq - r->count; }
uint32_t pressure_ring_overwritten(const pressure_ring_t *r)    { return r->overwritten; }
uint32_t pressure_ring_high_watermark(const pressure_ring_t *r) { return r->high_watermark; }
