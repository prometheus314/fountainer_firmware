// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_chunks — pure chunk assembler for the script_put / script_get
 * protocol transfer (docs/Scripting.md §10). A script (<= SCRIPT_MAX_BYTES)
 * travels as `total` Base64 chunks of SCRIPT_CHUNK_RAW bytes each, so one
 * signed `command` message stays below the cloud WS buffer (1 kB) and the
 * local frame (2 kB). No ESP-IDF, no JSON here: the protocol glue lives in
 * script_proto.c, the Base64 helpers are shared with web_auth.c.
 *
 * Callers: script_proto (cloud + local command path), web_auth
 * (web_base64_decode), host tests test/host/scripting/test_script_chunks.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "script_store.h"

#define SCRIPT_CHUNK_RAW   384u                        /* bytes per chunk      */
#define SCRIPT_CHUNK_B64   ((SCRIPT_CHUNK_RAW / 3u) * 4u)   /* 512 Base64 chars */
#define SCRIPT_CHUNKS_MAX  ((SCRIPT_MAX_BYTES + SCRIPT_CHUNK_RAW - 1u) / SCRIPT_CHUNK_RAW)

/* Strict Base64 (RFC 4648, '=' padding, no line breaks): decoded byte count,
 * 0 on any syntax error or when `cap` is too small. */
size_t script_b64_decode(const char *in, size_t in_len, uint8_t *out, size_t cap);

/* Base64-encode `len` bytes into `out` (NUL-terminated). Returns the number
 * of characters written (without NUL), 0 when `cap` is too small. */
size_t script_b64_encode(const uint8_t *in, size_t len, char *out, size_t cap);

/* Chunk count for a body of `size` bytes (0 for size 0). */
static inline uint16_t script_chunk_count(size_t size)
{
    return (uint16_t)((size + SCRIPT_CHUNK_RAW - 1u) / SCRIPT_CHUNK_RAW);
}

typedef struct {
    char    *buf;        /* heap, `size` bytes, NULL = no transfer open */
    size_t   size;       /* declared body size (bytes)                  */
    size_t   received;   /* bytes assembled so far                      */
    uint16_t total;      /* declared chunk count                        */
    uint16_t next_seq;   /* expected next chunk index                   */
    uint32_t crc;        /* declared CRC-32 of the whole body           */
} script_chunks_t;

typedef enum {
    SCRIPT_CHUNK_MORE = 0,  /* chunk accepted, transfer continues       */
    SCRIPT_CHUNK_DONE = 1,  /* last chunk accepted, body complete + CRC ok */
    SCRIPT_CHUNK_ERR  = 2,  /* rejected, see *err; the transfer is dropped */
} script_chunk_result_t;

/* Feed one chunk. seq 0 opens a new transfer (any open one is dropped);
 * the other chunks must arrive in order. A repeat of the chunk just
 * accepted (seq == next_seq - 1) is answered MORE/DONE again without
 * touching the buffer (idempotent retry). Errors (*err): "bad_request"
 * (seq >= total, total mismatch, size 0 or > total*RAW), "too_large"
 * (size > SCRIPT_MAX_BYTES; the tier limit is checked by script_proto), "seq_mismatch", "bad_base64", "chunk_size"
 * (decoded length does not fit the slot), "size_mismatch" (last chunk does
 * not complete `size`), "crc_mismatch", "no_mem". */
script_chunk_result_t script_chunks_put(script_chunks_t *c, uint16_t seq, uint16_t total,
                                        size_t size, uint32_t crc,
                                        const char *data_b64, size_t data_len,
                                        const char **err);

/* Complete body after SCRIPT_CHUNK_DONE (NULL otherwise). */
const char *script_chunks_body(const script_chunks_t *c, size_t *len);

/* Detach the complete body (after SCRIPT_CHUNK_DONE): returns the heap
 * buffer (caller frees) and leaves the assembler empty; NULL otherwise. */
char *script_chunks_take(script_chunks_t *c, size_t *len);

/* Drop the transfer and free the buffer. */
void script_chunks_reset(script_chunks_t *c);

/* Chunk `seq` of a body as Base64 into out (cap >= SCRIPT_CHUNK_B64 + 1).
 * Returns the character count, 0 when seq is out of range or cap too small. */
size_t script_chunks_get(const char *body, size_t size, uint16_t seq, char *out, size_t cap);
