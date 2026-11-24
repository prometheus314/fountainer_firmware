// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_chunks — see include/script_chunks.h. Pure C, host-tested.
 */
#include "script_chunks.h"

#include <stdlib.h>
#include <string.h>

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* b64_val — one Base64 alphabet character to its 6-bit value, -1 otherwise.
 * Called by: script_b64_decode
 */
static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* script_b64_decode — strict decoder: length multiple of 4, padding only at
 * the end (max two '='), no whitespace.
 * Called by: script_chunks_put, web_base64_decode, host tests, selftest
 * Calls: b64_val
 */
size_t script_b64_decode(const char *in, size_t in_len, uint8_t *out, size_t cap)
{
    if (!in || in_len == 0 || (in_len & 3u) != 0) return 0;
    size_t pad = 0;
    if (in[in_len - 1] == '=') pad++;
    if (pad && in[in_len - 2] == '=') pad++;
    size_t out_len = in_len / 4 * 3 - pad;
    if (out_len > cap) return 0;

    size_t o = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        int v[4];
        for (int k = 0; k < 4; k++) {
            char c = in[i + k];
            bool last_group = (i + 4 == in_len);
            if (c == '=') {
                /* '=' is legal only in the last group, positions 2 and 3,
                 * and only as many as `pad` says. */
                if (!last_group || k < 2 || (k == 2 && pad != 2)) return 0;
                v[k] = 0;
            } else {
                v[k] = b64_val(c);
                if (v[k] < 0) return 0;
            }
        }
        uint32_t trip = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) |
                        ((uint32_t)v[2] << 6)  |  (uint32_t)v[3];
        if (o < out_len) out[o++] = (uint8_t)(trip >> 16);
        if (o < out_len) out[o++] = (uint8_t)(trip >> 8);
        if (o < out_len) out[o++] = (uint8_t)trip;
    }
    return o;
}

/* script_b64_encode — standard encoder with '=' padding, NUL-terminated.
 * Called by: script_chunks_get, host tests
 */
size_t script_b64_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    size_t need = (len + 2u) / 3u * 4u;
    if (!out || cap < need + 1u) return 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t trip = (uint32_t)in[i] << 16;
        if (i + 1 < len) trip |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < len) trip |= (uint32_t)in[i + 2];
        out[o++] = B64[(trip >> 18) & 63u];
        out[o++] = B64[(trip >> 12) & 63u];
        out[o++] = (i + 1 < len) ? B64[(trip >> 6) & 63u] : '=';
        out[o++] = (i + 2 < len) ? B64[trip & 63u] : '=';
    }
    out[o] = '\0';
    return o;
}

/* fail — drop the transfer and report `why`.
 * Called by: script_chunks_put
 */
static script_chunk_result_t fail(script_chunks_t *c, const char *why, const char **err)
{
    script_chunks_reset(c);
    if (err) *err = why;
    return SCRIPT_CHUNK_ERR;
}

/* script_chunks_put — see header.
 * Called by: script_proto (script_put), host tests, selftest
 * Calls: script_b64_decode, script_crc32, malloc
 */
script_chunk_result_t script_chunks_put(script_chunks_t *c, uint16_t seq, uint16_t total,
                                        size_t size, uint32_t crc,
                                        const char *data_b64, size_t data_len,
                                        const char **err)
{
    if (err) *err = NULL;
    if (!c || !data_b64) return fail(c, "bad_request", err);
    if (size > SCRIPT_MAX_BYTES) return fail(c, "too_large", err);
    if (total == 0 || seq >= total || size == 0 ||
        total != script_chunk_count(size) || data_len > SCRIPT_CHUNK_B64)
        return fail(c, "bad_request", err);

    if (seq == 0) {
        script_chunks_reset(c);
        c->buf = malloc(size);
        if (!c->buf) return fail(c, "no_mem", err);
        c->size = size; c->total = total; c->crc = crc;
        c->received = 0; c->next_seq = 0;
    } else {
        if (!c->buf || total != c->total || size != c->size || crc != c->crc)
            return fail(c, "seq_mismatch", err);
        if (seq + 1u == c->next_seq)              /* retry of the last chunk */
            return (c->received == c->size) ? SCRIPT_CHUNK_DONE : SCRIPT_CHUNK_MORE;
        if (seq != c->next_seq) return fail(c, "seq_mismatch", err);
    }

    uint8_t raw[SCRIPT_CHUNK_RAW];
    size_t n = script_b64_decode(data_b64, data_len, raw, sizeof raw);
    if (n == 0) return fail(c, "bad_base64", err);
    size_t slot = (size_t)seq * SCRIPT_CHUNK_RAW;
    size_t want = (seq + 1u == total) ? (c->size - slot) : SCRIPT_CHUNK_RAW;
    if (n != want) return fail(c, "chunk_size", err);
    memcpy(c->buf + slot, raw, n);
    c->received = slot + n;
    c->next_seq = (uint16_t)(seq + 1u);

    if (c->next_seq < c->total) return SCRIPT_CHUNK_MORE;
    if (c->received != c->size) return fail(c, "size_mismatch", err);
    if (script_crc32(c->buf, c->size) != c->crc) return fail(c, "crc_mismatch", err);
    return SCRIPT_CHUNK_DONE;
}

/* script_chunks_body — see header. */
const char *script_chunks_body(const script_chunks_t *c, size_t *len)
{
    if (!c || !c->buf || c->received != c->size) { if (len) *len = 0; return NULL; }
    if (len) *len = c->size;
    return c->buf;
}

/* script_chunks_take — see header. */
char *script_chunks_take(script_chunks_t *c, size_t *len)
{
    if (!c || !c->buf || c->received != c->size) { if (len) *len = 0; return NULL; }
    char *p = c->buf;
    if (len) *len = c->size;
    memset(c, 0, sizeof *c);
    return p;
}

/* script_chunks_reset — see header. */
void script_chunks_reset(script_chunks_t *c)
{
    if (!c) return;
    free(c->buf);
    memset(c, 0, sizeof *c);
}

/* script_chunks_get — see header.
 * Called by: script_proto (script_get), host tests
 * Calls: script_b64_encode
 */
size_t script_chunks_get(const char *body, size_t size, uint16_t seq, char *out, size_t cap)
{
    if (!body || size == 0 || seq >= script_chunk_count(size)) return 0;
    size_t off = (size_t)seq * SCRIPT_CHUNK_RAW;
    size_t n = size - off;
    if (n > SCRIPT_CHUNK_RAW) n = SCRIPT_CHUNK_RAW;
    return script_b64_encode((const uint8_t *)body + off, n, out, cap);
}
