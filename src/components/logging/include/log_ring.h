// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =============================================================
 * log_ring — statischer Byte-Ring mit variabel langen Records
 * (Entwurf/logger_datenstruktuer.md). Vollstaendig generisch:
 * kein ESP-IDF, kein FreeRTOS, kein Heap — Synchronisation ist
 * Sache des Aufrufers (kurze Critical Section um push/read).
 *
 * Record-Layout (explizit byteweise serialisiert, LE):
 *   off len Feld
 *   0   1   record_size  Gesamtgroesse; 0 = Wrap-Marker
 *   1   1   level
 *   2   1   module
 *   3   1   flags        Bits0-2 argc, Bit3 TRUNCATED
 *   4   2   event_id
 *   6   4   seq          (u32 — Wire-Format braucht u32, nicht u16)
 *   10  4   uptime_ms
 *   14  4*argc args      (i32, unaligned -> memcpy)
 *   ..  N+1  text        '\0'-terminiert, N <= LOG_RING_MAX_TEXT
 *
 * FIFO mit DROP_OLDEST: passt ein neuer Record nicht, weichen die
 * aeltesten (overwritten zaehlt sie, first_seq rueckt nach — der
 * Verlust ist damit nie still). Records werden nie ueber das
 * Pufferende gesplittet (Wrap-Marker record_size == 0).
 * ============================================================= */

#define LOG_RING_HDR_SIZE       14u
#define LOG_RING_MAX_TEXT       47u   /* + '\0'; passt in log_record_t.strText[48] */
#define LOG_RING_MAX_ARGS       4u
#define LOG_RING_RECORD_MIN     (LOG_RING_HDR_SIZE + 1u)
#define LOG_RING_RECORD_MAX     (LOG_RING_HDR_SIZE + 4u * LOG_RING_MAX_ARGS + \
                                 LOG_RING_MAX_TEXT + 1u)

#define LOG_RING_FLAG_ARGC_MASK 0x07u
#define LOG_RING_FLAG_TRUNCATED 0x08u

typedef struct {
    uint8_t  *buf;
    uint16_t  capacity;      /* Bytes; Offsets sind u16 -> max 65535       */
    uint16_t  head;          /* Schreibposition (naechster Record)         */
    uint16_t  tail;          /* Offset des aeltesten Records               */
    uint16_t  used;          /* belegte Bytes inkl. Wrap-Luecke            */
    uint16_t  count;         /* gueltige Records                           */
    uint32_t  next_seq;      /* Seq des NAECHSTEN Records (Start 1)        */
    uint32_t  first_seq;     /* Seq des aeltesten Records; == next_seq bei leer */
    uint32_t  overwritten;   /* verdraengte Records seit Init              */
} log_ring_t;

/* Dekodierte Sicht auf einen Record; text zeigt in den Ringpuffer und ist
 * nur gueltig, solange der Aufrufer den Ring gegen Schreiber sperrt. */
typedef struct {
    uint8_t     level;
    uint8_t     module;
    uint8_t     flags;
    uint8_t     argc;
    uint16_t    event_id;
    uint32_t    seq;
    uint32_t    uptime_ms;
    int32_t     args[LOG_RING_MAX_ARGS];
    const char *text;
} log_ring_view_t;

typedef struct {
    const log_ring_t *ring;
    uint16_t          pos;
    uint16_t          remaining;
} log_ring_iter_t;

void     log_ring_init(log_ring_t *ring, uint8_t *buf, uint16_t capacity_bytes);

/* Verwirft den Inhalt, behaelt aber next_seq (Konsument sieht die Luecke). */
void     log_ring_clear(log_ring_t *ring);

/* Schreibt einen Record (Text > LOG_RING_MAX_TEXT wird gekuerzt und mit
 * TRUNCATED markiert; argc wird geklemmt). Liefert die vergebene Seq. */
uint32_t log_ring_push(log_ring_t *ring, uint8_t level, uint8_t module,
                       uint16_t event_id, uint32_t uptime_ms,
                       const int32_t *args, uint8_t argc, const char *text);

/* Accessors: valid records / oldest stored seq (== next_seq when empty) /
 * seq of the next push / records evicted since init. Read under the
 * owner's lock when a consistent set is required. */
uint16_t log_ring_count(const log_ring_t *ring);
uint32_t log_ring_first_seq(const log_ring_t *ring);
uint32_t log_ring_next_seq(const log_ring_t *ring);
uint32_t log_ring_overwritten(const log_ring_t *ring);

/* Read cursor over the stored records, oldest first. begin() positions at
 * the tail; next() decodes one record into *out (text points into the
 * buffer — lock the ring for the whole iteration) and returns false at the
 * end or on a corrupt size field. */
void     log_ring_iter_begin(const log_ring_t *ring, log_ring_iter_t *it);
bool     log_ring_iter_next(log_ring_iter_t *it, log_ring_view_t *out);

/* Spult vor bis zum ersten Record mit seq > since_seq — reine Header-Spruenge
 * (record_size/seq), ohne die uebersprungenen Records zu dekodieren. */
void     log_ring_iter_seek(log_ring_iter_t *it, uint32_t since_seq);

#ifdef __cplusplus
}
#endif
