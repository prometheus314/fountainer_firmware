// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test: script_chunks (Base64 + chunk assembler, pure). Order, gaps,
 * duplicates, size limit, CRC mismatch, encoder/decoder round trips.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "tcheck.h"
#include "script_chunks.h"

static script_chunks_t g_rx;
static const char *g_err;

/* put_chunk — slice `body` like the server does and feed chunk `seq`. */
static script_chunk_result_t put_chunk(const char *body, size_t size, uint16_t seq, uint32_t crc)
{
    char b64[SCRIPT_CHUNK_B64 + 1];
    size_t n = script_chunks_get(body, size, seq, b64, sizeof b64);
    return script_chunks_put(&g_rx, seq, script_chunk_count(size), size, crc, b64, n, &g_err);
}

static void suite_base64(void)
{
    uint8_t out[64]; char enc[128];
    const struct { const char *raw, *b64; } v[] = {
        { "", "" }, { "f", "Zg==" }, { "fo", "Zm8=" }, { "foo", "Zm9v" },
        { "foob", "Zm9vYg==" }, { "fooba", "Zm9vYmE=" }, { "foobar", "Zm9vYmFy" } };
    for (size_t i = 1; i < sizeof v / sizeof v[0]; i++) {
        size_t n = script_b64_encode((const uint8_t *)v[i].raw, strlen(v[i].raw), enc, sizeof enc);
        TCHECK(n == strlen(v[i].b64) && !strcmp(enc, v[i].b64), "encode '%s' -> %s", v[i].raw, enc);
        size_t d = script_b64_decode(v[i].b64, strlen(v[i].b64), out, sizeof out);
        TCHECK(d == strlen(v[i].raw) && !memcmp(out, v[i].raw, d), "decode %s", v[i].b64);
    }
    TCHECK(script_b64_encode((const uint8_t *)"", 0, enc, sizeof enc) == 0 && enc[0] == '\0', "encode leer");
    TCHECK(script_b64_encode((const uint8_t *)"foo", 3, enc, 4) == 0, "encode: cap zu klein");
    TCHECK(script_b64_decode("Zm9v", 4, out, 2) == 0, "decode: cap zu klein");
    TCHECK(script_b64_decode("Zm9", 3, out, 8) == 0, "decode: Laenge nicht durch 4 teilbar");
    TCHECK(script_b64_decode("Zm=v", 4, out, 8) == 0, "decode: Padding in der Mitte");
    TCHECK(script_b64_decode("Zm9v\n", 5, out, 8) == 0, "decode: Zeilenumbruch");
    TCHECK(script_b64_decode("Zm 9", 4, out, 8) == 0, "decode: Leerzeichen");
    /* Binaer-Roundtrip aller Bytewerte. */
    uint8_t all[256]; char big[400]; uint8_t back[256];
    for (int i = 0; i < 256; i++) all[i] = (uint8_t)i;
    size_t n = script_b64_encode(all, 256, big, sizeof big);
    TCHECK(n == 344, "256 Bytes -> 344 Zeichen (%zu)", n);
    TCHECK(script_b64_decode(big, n, back, sizeof back) == 256 && !memcmp(all, back, 256), "Roundtrip 0..255");
    TCHECK(script_chunk_count(0) == 0 && script_chunk_count(1) == 1 && script_chunk_count(384) == 1 &&
           script_chunk_count(385) == 2 && script_chunk_count(4096) == 11 && script_chunk_count(16384) == 43, "chunk_count");
    TCHECK(SCRIPT_CHUNK_B64 == 512 && SCRIPT_CHUNKS_MAX == 43 && SCRIPT_MAX_BYTES == 16384, "Konstanten 512 / 43 / 16384");
}

static char *make_body(size_t n)
{
    char *b = malloc(n + 1);
    for (size_t i = 0; i < n; i++) b[i] = (char)('a' + (i * 7 + i / 13) % 26);
    b[n] = '\0';
    return b;
}

static void suite_assemble(void)
{
    memset(&g_rx, 0, sizeof g_rx);
    /* Einzelchunk. */
    const char *s1 = "function tick() {}";
    uint32_t c1 = script_crc32(s1, strlen(s1));
    TCHECK(put_chunk(s1, strlen(s1), 0, c1) == SCRIPT_CHUNK_DONE, "1 Chunk -> DONE (%s)", g_err ? g_err : "");
    size_t len = 0; const char *body = script_chunks_body(&g_rx, &len);
    TCHECK(body && len == strlen(s1) && !memcmp(body, s1, len), "Body identisch");
    script_chunks_reset(&g_rx);
    TCHECK(g_rx.buf == NULL && script_chunks_body(&g_rx, &len) == NULL && len == 0, "reset leert");

    /* 1000 Bytes -> 3 Chunks (384, 384, 232) in Reihenfolge. */
    char *b = make_body(1000);
    uint32_t crc = script_crc32(b, 1000);
    TCHECK(script_chunk_count(1000) == 3, "3 Chunks");
    TCHECK(put_chunk(b, 1000, 0, crc) == SCRIPT_CHUNK_MORE && g_rx.received == 384, "seq 0 -> MORE, 384 B");
    TCHECK(put_chunk(b, 1000, 1, crc) == SCRIPT_CHUNK_MORE && g_rx.received == 768, "seq 1 -> MORE, 768 B");
    TCHECK(put_chunk(b, 1000, 1, crc) == SCRIPT_CHUNK_MORE && g_rx.received == 768, "Wiederholung seq 1 toleriert");
    TCHECK(put_chunk(b, 1000, 2, crc) == SCRIPT_CHUNK_DONE && g_rx.received == 1000, "seq 2 -> DONE");
    body = script_chunks_body(&g_rx, &len);
    TCHECK(body && len == 1000 && !memcmp(body, b, 1000), "1000-B-Body identisch");
    TCHECK(put_chunk(b, 1000, 2, crc) == SCRIPT_CHUNK_DONE, "Wiederholung des letzten Chunks -> DONE");
    script_chunks_reset(&g_rx);

    /* Luecke: seq 2 ohne seq 1. */
    TCHECK(put_chunk(b, 1000, 0, crc) == SCRIPT_CHUNK_MORE, "neu: seq 0");
    TCHECK(put_chunk(b, 1000, 2, crc) == SCRIPT_CHUNK_ERR && !strcmp(g_err, "seq_mismatch"), "Luecke -> seq_mismatch");
    TCHECK(g_rx.buf == NULL, "Transfer verworfen");
    TCHECK(put_chunk(b, 1000, 1, crc) == SCRIPT_CHUNK_ERR && !strcmp(g_err, "seq_mismatch"), "seq 1 ohne Transfer -> seq_mismatch");
    /* seq 0 startet immer neu, auch mitten im Transfer. */
    TCHECK(put_chunk(b, 1000, 0, crc) == SCRIPT_CHUNK_MORE && put_chunk(b, 1000, 1, crc) == SCRIPT_CHUNK_MORE, "0,1");
    TCHECK(put_chunk(b, 1000, 0, crc) == SCRIPT_CHUNK_MORE && g_rx.received == 384, "seq 0 -> Neustart");
    /* Anderer Header (size/crc) mitten im Transfer. */
    TCHECK(put_chunk(b, 1000, 1, crc ^ 1u) == SCRIPT_CHUNK_ERR && !strcmp(g_err, "seq_mismatch"), "anderer Header -> seq_mismatch");

    /* CRC-Fehler erst am Ende erkannt. */
    TCHECK(put_chunk(b, 1000, 0, crc ^ 1u) == SCRIPT_CHUNK_MORE && put_chunk(b, 1000, 1, crc ^ 1u) == SCRIPT_CHUNK_MORE, "0,1 mit falscher CRC");
    TCHECK(put_chunk(b, 1000, 2, crc ^ 1u) == SCRIPT_CHUNK_ERR && !strcmp(g_err, "crc_mismatch"), "crc_mismatch am Ende");
    TCHECK(g_rx.buf == NULL, "verworfen");

    /* Kaputte Daten. */
    TCHECK(script_chunks_put(&g_rx, 0, 3, 1000, crc, "Zm9v!A==", 8, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "bad_base64"), "bad_base64");
    TCHECK(script_chunks_put(&g_rx, 0, 3, 1000, crc, "Zm9v", 4, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "chunk_size"), "zu kurzer Chunk -> chunk_size");
    /* Header-Pruefungen. */
    TCHECK(script_chunks_put(&g_rx, 0, 2, 1000, crc, "Zm9v", 4, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "bad_request"), "total passt nicht zu size");
    TCHECK(script_chunks_put(&g_rx, 3, 3, 1000, crc, "Zm9v", 4, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "bad_request"), "seq >= total");
    TCHECK(script_chunks_put(&g_rx, 0, 0, 0, 0, "Zm9v", 4, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "bad_request"), "size 0");
    TCHECK(script_chunks_put(&g_rx, 0, 43, SCRIPT_MAX_BYTES + 1, crc, "Zm9v", 4, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "too_large"), "size > SCRIPT_MAX_BYTES -> too_large");
    char longb64[SCRIPT_CHUNK_B64 + 5]; memset(longb64, 'A', sizeof longb64 - 1); longb64[sizeof longb64 - 1] = 0;
    TCHECK(script_chunks_put(&g_rx, 0, 3, 1000, crc, longb64, sizeof longb64 - 1, &g_err) == SCRIPT_CHUNK_ERR &&
           !strcmp(g_err, "bad_request"), "data > 512 Zeichen");
    TCHECK(script_chunks_put(&g_rx, 0, 3, 1000, crc, NULL, 0, &g_err) == SCRIPT_CHUNK_ERR, "data NULL");
    free(b);

    /* 4096 B (NVS-Stufe) -> 11 Chunks, letzter 256 B; take() uebernimmt den Puffer. */
    b = make_body(4096);
    crc = script_crc32(b, 4096);
    script_chunk_result_t r = SCRIPT_CHUNK_MORE;
    for (uint16_t i = 0; i < 11 && r == SCRIPT_CHUNK_MORE; i++) r = put_chunk(b, 4096, i, crc);
    body = script_chunks_body(&g_rx, &len);
    TCHECK(r == SCRIPT_CHUNK_DONE && len == 4096 && !memcmp(body, b, len), "4096 B in 11 Chunks");
    char *taken = script_chunks_take(&g_rx, &len);
    TCHECK(taken == body && len == 4096 && g_rx.buf == NULL && script_chunks_take(&g_rx, &len) == NULL,
           "take: Puffer uebernommen, Assembler leer");
    free(taken);
    /* script_chunks_get Grenzen. */
    char out[SCRIPT_CHUNK_B64 + 1];
    TCHECK(script_chunks_get(b, 4096, 10, out, sizeof out) == 344, "letzter Chunk 256 B -> 344 Zeichen");
    TCHECK(script_chunks_get(b, 4096, 11, out, sizeof out) == 0, "seq 11 ausserhalb");
    TCHECK(script_chunks_get(b, 4096, 0, out, 100) == 0, "cap zu klein");
    free(b);
    /* Maximum 16384 B -> 43 Chunks, letzter 256 B. */
    b = make_body(SCRIPT_MAX_BYTES);
    crc = script_crc32(b, SCRIPT_MAX_BYTES);
    r = SCRIPT_CHUNK_MORE;
    for (uint16_t i = 0; i < 43 && r == SCRIPT_CHUNK_MORE; i++) r = put_chunk(b, SCRIPT_MAX_BYTES, i, crc);
    body = script_chunks_body(&g_rx, &len);
    TCHECK(r == SCRIPT_CHUNK_DONE && len == SCRIPT_MAX_BYTES && !memcmp(body, b, len), "16384 B in 43 Chunks");
    script_chunks_reset(&g_rx);
    TCHECK(script_chunks_get(b, SCRIPT_MAX_BYTES, 42, out, sizeof out) == 344, "letzter Chunk 256 B");
    TCHECK(script_chunks_get(b, 0, 0, out, sizeof out) == 0, "leerer Body");
    free(b);
}

int main(void)
{
    suite_base64();
    suite_assemble();
    return tcheck_summary("test_script_chunks");
}
