// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "log_ring.h"

#include <string.h>

/* Module overview — log_ring.c
 *
 * Generic byte ring for variable-length log records (layout in log_ring.h).
 * PURE C: no ESP-IDF, no FreeRTOS, no heap, no locking — the owner
 * (logging_core.c) wraps every call in a portMUX critical section and runs
 * the same code unchanged in the host test (test/host/test_log_ring.c).
 *
 * Data model: one log_ring_t (head/tail/used/count + seq bookkeeping) over a
 * caller-supplied byte buffer. Records never straddle the buffer end; a
 * wrap gap at the end is marked with a 0 size byte. Eviction is DROP_OLDEST,
 * accounted in `overwritten` and visible to readers via first_seq.
 *
 * Upstream: logging_core.c (push/iterate under lock). Downstream: none.
 */

/* ----- LE-Serialisierung (unaligned-sicher, toolchain-neutral) ---------- */

/* wr_u16 — store a 16-bit value little-endian at an arbitrary (unaligned) address.
 *
 * Called by: log_ring_push (event_id field)
 * Related: rd_u16 (inverse), record layout in log_ring.h
 */
static void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

/* wr_u32 — store a 32-bit value little-endian at an arbitrary (unaligned) address.
 *
 * Called by: log_ring_push (seq, uptime_ms, args[])
 * Related: rd_u32 (inverse)
 */
static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* rd_u16 — load a little-endian 16-bit value from an arbitrary (unaligned) address.
 *
 * Called by: log_ring_iter_next (event_id)
 * Related: wr_u16
 */
static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* rd_u32 — load a little-endian 32-bit value from an arbitrary (unaligned) address.
 *
 * Called by: log_ring_iter_next (seq, uptime_ms, args), log_ring_iter_seek (seq)
 * Related: wr_u32
 */
static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ----- interne Helfer --------------------------------------------------- */

/* at_wrap_gap — true when `pos` holds the wrap marker (size byte 0) instead of a record.
 *
 * Ein Record-Offset ist genau dann eine Wrap-Luecke, wenn dort der Marker 0
 * steht (eine Luecke traegt immer den Marker; der Exact-Fit-Fall erzeugt
 * keine Luecke, weil head dann natuerlich auf 0 wrappt).
 * A real record always starts with size >= LOG_RING_RECORD_MIN, so 0 is unambiguous.
 * Called by: discard_oldest
 * Related: log_ring_push (writes the marker), record_at (skips it when reading)
 */
static bool at_wrap_gap(const log_ring_t *r, uint16_t pos)
{
    return r->buf[pos] == 0u;
}

/* discard_oldest — evict the oldest record (DROP_OLDEST step) and account the loss.
 *
 * Verwirft den aeltesten Record (Wrap-Luecke davor wird mit freigegeben).
 * Advances tail past the record (and past a wrap gap sitting at tail first),
 * shrinks `used`, decrements count, bumps first_seq and `overwritten`. When
 * the ring becomes empty head/tail/used are normalised to 0 so the next push
 * starts at the buffer beginning. No-op on an empty ring.
 * Called by: log_ring_push (space-making loop)
 * Related: log_ring_t.overwritten -> log_stats_t.ulDropped -> DP Log_Dropped
 */
static void discard_oldest(log_ring_t *r)
{
    if (r->count == 0) return;

    if (at_wrap_gap(r, r->tail)) {
        r->used = (uint16_t)(r->used - (r->capacity - r->tail));
        r->tail = 0;
    }
    uint8_t size = r->buf[r->tail];
    r->used = (uint16_t)(r->used - size);
    r->tail = (uint16_t)(r->tail + size);
    if (r->tail == r->capacity) r->tail = 0;
    r->count--;
    r->first_seq++;
    r->overwritten++;

    if (r->count == 0) {           /* leer: Positionen normalisieren */
        r->head = 0;
        r->tail = 0;
        r->used = 0;
    }
}

/* ----- Public API ------------------------------------------------------- */

/* log_ring_init — bind the ring to a caller-owned buffer and reset all bookkeeping.
 *
 * Sequence numbering starts at 1 (0 is "unknown" on the wire). The buffer is
 * not zeroed; stale bytes are harmless because tail only ever lands on record
 * starts or markers written by this module.
 * Called by: logging_init_early (logging_core.c), host test
 * Related: log_ring_clear (content reset that keeps the seq counter)
 */
void log_ring_init(log_ring_t *r, uint8_t *buf, uint16_t capacity_bytes)
{
    memset(r, 0, sizeof(*r));
    r->buf = buf;
    r->capacity = capacity_bytes;
    r->next_seq = 1;
    r->first_seq = 1;
}

/* log_ring_clear — drop every record but keep next_seq (consumer sees a gap, not a reset).
 *
 * first_seq jumps to next_seq, so a server polling with since_seq notices the
 * discarded range via first_seq_available/overflow. `overwritten` is NOT
 * incremented (an explicit clear is not a loss).
 * Called by: logging_clear_runtime (Log_Command=1 via task_com log_command_handle)
 * Related: log_ring_init
 */
void log_ring_clear(log_ring_t *r)
{
    r->head = 0;
    r->tail = 0;
    r->used = 0;
    r->count = 0;
    r->first_seq = r->next_seq;    /* Seq zaehlt weiter -> Luecke sichtbar */
}

/* log_ring_push — serialise one record into the ring, evicting the oldest as needed.
 *
 * Clamps argc to LOG_RING_MAX_ARGS, truncates text to LOG_RING_MAX_TEXT (sets
 * the TRUNCATED flag), then makes room: first enough free bytes overall, then
 * a contiguous run at head — if the tail end is too short a wrap marker (0)
 * is written there and head restarts at 0. Each loop iteration evicts at
 * least one record, so the loop is bounded (fit for a critical section).
 * Returns the assigned sequence number (monotonic per boot, never reused).
 * Caller must hold the owner's lock (logging_core.c portMUX).
 * Called by: logging_emit (logging_core.c), host test
 * Calls: discard_oldest, wr_u16, wr_u32
 * Related: log_ring_iter_next (decoder of this layout), log_ring.h record layout
 */
uint32_t log_ring_push(log_ring_t *r, uint8_t level, uint8_t module,
                       uint16_t event_id, uint32_t uptime_ms,
                       const int32_t *args, uint8_t argc, const char *text)
{
    if (argc > LOG_RING_MAX_ARGS) argc = LOG_RING_MAX_ARGS;
    if (!args) argc = 0;

    size_t text_len = text ? strlen(text) : 0;
    uint8_t flags = argc;
    if (text_len > LOG_RING_MAX_TEXT) {
        text_len = LOG_RING_MAX_TEXT;
        flags |= LOG_RING_FLAG_TRUNCATED;
    }
    uint16_t needed = (uint16_t)(LOG_RING_HDR_SIZE + 4u * argc + text_len + 1u);

    /* Platz schaffen: erst global genug frei, dann zusammenhaengend am head.
     * Jede Iteration verwirft mindestens einen Record -> hart begrenzt
     * (needed <= 78, Min-Record 15: wenige Runden, Critical-Section-tauglich). */
    for (;;) {
        uint16_t free_bytes = (uint16_t)(r->capacity - r->used);
        if (free_bytes < needed) { discard_oldest(r); continue; }

        if (r->count == 0) { r->head = 0; r->tail = 0; }

        if (r->count == 0 || r->head >= r->tail) {
            uint16_t end_space = (uint16_t)(r->capacity - r->head);
            if (end_space >= needed) break;                  /* passt am Ende */
            if ((uint16_t)(free_bytes - end_space) < needed) {
                discard_oldest(r);                            /* Anfang raeumen */
                continue;
            }
            r->buf[r->head] = 0;                              /* Wrap-Marker  */
            r->used = (uint16_t)(r->used + end_space);
            r->head = 0;
            break;
        }
        /* head < tail: freie Region [head, tail) ist zusammenhaengend und
         * free_bytes >= needed wurde oben geprueft. */
        break;
    }

    uint32_t seq = r->next_seq++;
    uint8_t *p = &r->buf[r->head];
    p[0] = (uint8_t)needed;
    p[1] = level;
    p[2] = module;
    p[3] = flags;
    wr_u16(&p[4], event_id);
    wr_u32(&p[6], seq);
    wr_u32(&p[10], uptime_ms);
    for (uint8_t i = 0; i < argc; i++)
        wr_u32(&p[LOG_RING_HDR_SIZE + 4u * i], (uint32_t)args[i]);
    if (text_len) memcpy(&p[LOG_RING_HDR_SIZE + 4u * argc], text, text_len);
    p[needed - 1u] = '\0';

    r->head = (uint16_t)(r->head + needed);
    if (r->head == r->capacity) r->head = 0;
    r->used = (uint16_t)(r->used + needed);
    r->count++;
    if (r->count == 1) r->first_seq = seq;
    return seq;
}

/* log_ring_count / log_ring_first_seq / log_ring_next_seq / log_ring_overwritten —
 * plain accessors for the ring bookkeeping (valid records, oldest seq still
 * stored, seq of the NEXT push, evicted records since init).
 *
 * Read under the owner's lock when a consistent set is needed.
 * Called by: stats_fill_locked (logging_core.c) -> log_stats_t -> log_batch body /
 *            DPs Log_Next_Seq, Log_Dropped
 */
uint16_t log_ring_count(const log_ring_t *r)       { return r->count; }
uint32_t log_ring_first_seq(const log_ring_t *r)   { return r->first_seq; }
uint32_t log_ring_next_seq(const log_ring_t *r)    { return r->next_seq; }
uint32_t log_ring_overwritten(const log_ring_t *r) { return r->overwritten; }

/* log_ring_iter_begin — start a read cursor at the oldest record.
 *
 * The iterator snapshots count; it is only valid while the ring is locked
 * against writers (the view's text pointer points into the buffer).
 * Called by: logging_read_since (logging_core.c), host test
 * Related: log_ring_iter_next, log_ring_iter_seek
 */
void log_ring_iter_begin(const log_ring_t *r, log_ring_iter_t *it)
{
    it->ring = r;
    it->pos = r->tail;
    it->remaining = r->count;
}

/* record_at — resolve the record start at *pos (skipping a wrap marker) and validate it.
 *
 * Validierung (Entwurf §33): kaputte Groessenfelder brechen die Iteration ab
 * statt mit wilden Offsets weiterzulaufen.
 * On success *pos is the (possibly wrapped) record offset and *size_out its
 * total size; returns false if the size byte is outside
 * [LOG_RING_RECORD_MIN, LOG_RING_RECORD_MAX] or the record would overrun the
 * buffer — callers then end the iteration.
 * Called by: log_ring_iter_next, log_ring_iter_seek
 * Related: at_wrap_gap (writer-side twin of the marker check)
 */
static bool record_at(const log_ring_t *r, uint16_t *pos, uint8_t *size_out)
{
    uint16_t pos_local = *pos;
    if (pos_local >= r->capacity) return false;
    if (r->buf[pos_local] == 0u) pos_local = 0;              /* Wrap-Luecke */
    uint8_t size = r->buf[pos_local];
    if (size < LOG_RING_RECORD_MIN || size > LOG_RING_RECORD_MAX) return false;
    if ((uint32_t)pos_local + size > r->capacity) return false;
    *pos = pos_local;
    *size_out = size;
    return true;
}

/* log_ring_iter_next — decode the record under the cursor into a view and advance.
 *
 * Fills level/module/flags/argc/event_id/seq/uptime_ms/args; `out->text`
 * points INTO the ring buffer (valid only while the ring stays locked).
 * Returns false when no records remain or the ring content is corrupt
 * (record_at failed — remaining is forced to 0).
 * Called by: logging_read_since (logging_core.c), host test
 * Calls: record_at, rd_u16, rd_u32
 * Related: log_ring_push (encoder), log_ring_view_t
 */
bool log_ring_iter_next(log_ring_iter_t *it, log_ring_view_t *out)
{
    if (it->remaining == 0) return false;
    const log_ring_t *r = it->ring;

    uint16_t pos = it->pos;
    uint8_t size;
    if (!record_at(r, &pos, &size)) { it->remaining = 0; return false; }

    const uint8_t *p = &r->buf[pos];
    out->level     = p[1];
    out->module    = p[2];
    out->flags     = p[3];
    out->argc      = (uint8_t)(p[3] & LOG_RING_FLAG_ARGC_MASK);
    if (out->argc > LOG_RING_MAX_ARGS) out->argc = LOG_RING_MAX_ARGS;
    out->event_id  = rd_u16(&p[4]);
    out->seq       = rd_u32(&p[6]);
    out->uptime_ms = rd_u32(&p[10]);
    memset(out->args, 0, sizeof(out->args));
    for (uint8_t i = 0; i < out->argc; i++)
        out->args[i] = (int32_t)rd_u32(&p[LOG_RING_HDR_SIZE + 4u * i]);
    out->text = (const char *)&p[LOG_RING_HDR_SIZE + 4u * out->argc];

    pos = (uint16_t)(pos + size);
    if (pos == r->capacity) pos = 0;
    it->pos = pos;
    it->remaining--;
    return true;
}

/* log_ring_iter_seek — fast-forward the cursor to the first record with seq > since_seq.
 *
 * Only reads size + seq header fields (offsets 0 and 6) of the skipped
 * records; no full decode. Leaves the iterator exhausted if every record is
 * older or the content is corrupt. Implements the server's since_seq cursor
 * for log_read (Logging_v1.md).
 * Called by: logging_read_since (logging_core.c), host test
 * Calls: record_at, rd_u32
 * Related: log_ring_iter_begin / log_ring_iter_next
 */
void log_ring_iter_seek(log_ring_iter_t *it, uint32_t since_seq)
{
    const log_ring_t *r = it->ring;
    while (it->remaining > 0) {
        uint16_t pos = it->pos;
        uint8_t size;
        if (!record_at(r, &pos, &size)) { it->remaining = 0; return; }
        if (rd_u32(&r->buf[pos + 6]) > since_seq) { it->pos = pos; return; }
        pos = (uint16_t)(pos + size);
        if (pos == r->capacity) pos = 0;
        it->pos = pos;
        it->remaining--;
    }
}
