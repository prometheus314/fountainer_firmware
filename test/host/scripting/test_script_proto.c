// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test: script_proto - script_put / script_get as cJSON command
 * messages through the real scripting.c (runner mock, in-memory NVS):
 * chunked upload -> staged -> Script_Command 1 -> stored; download chunks
 * reassemble to the same body; error answers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tcheck.h"
#include "cJSON.h"
#include "scripting.h"
#include "script_proto.h"
#include "script_chunks.h"
#include "datapoints.h"
#include "nvs.h"
#include "esp_partition.h"
#include "script_runner_mock.h"

static void fresh(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    runner_mock_reset();
    dp_identity_t id = { 1, "test", "0.0.0", 0 };
    dp_init(&id);
    TCHECK(scripting_init(), "scripting_init");
    script_proto_abort();
    const char *err; scripting_command(SCRIPT_CMD_RESET, &err);
}

/* cmd - run one command message, return the result object (caller deletes). */
static cJSON *cmd(cJSON *msg)
{
    cJSON *res = cJSON_CreateObject();
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(msg, "command");
    bool handled = script_proto_command(cJSON_IsString(c) ? c->valuestring : NULL, msg, res);
    cJSON_Delete(msg);
    if (!handled) cJSON_AddStringToObject(res, "status", "unhandled");
    return res;
}
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(it) ? it->valuestring : "";
}
static double num(const cJSON *o, const char *k)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(it) ? it->valuedouble : -1;
}
static cJSON *put_msg(const char *body, size_t size, uint16_t seq, uint32_t crc)
{
    char b64[SCRIPT_CHUNK_B64 + 1];
    script_chunks_get(body, size, seq, b64, sizeof b64);
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "command", "script_put");
    cJSON_AddNumberToObject(m, "seq", seq);
    cJSON_AddNumberToObject(m, "total", script_chunk_count(size));
    cJSON_AddNumberToObject(m, "size", (double)size);
    cJSON_AddNumberToObject(m, "crc", (double)crc);
    cJSON_AddStringToObject(m, "data", b64);
    return m;
}
static cJSON *get_msg(int seq)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "command", "script_get");
    if (seq >= 0) cJSON_AddNumberToObject(m, "seq", seq);
    return m;
}
static char *make_body(size_t n)
{
    char *b = malloc(n + 1);
    const char *head = "var n = 0;\nfunction tick() { n++; }\n/*";
    size_t h = strlen(head);
    memcpy(b, head, h);
    for (size_t i = h; i < n; i++) b[i] = (char)('a' + (i * 7 + i / 13) % 26);
    if (n > h + 2) { b[n - 2] = '*'; b[n - 1] = '/'; }
    b[n] = '\0';
    return b;
}

static void suite_put(void)
{
    fresh();
    cJSON *r;
    /* A foreign command is not touched. */
    cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "command", "set_state");
    r = cmd(m); TCHECK(!strcmp(str(r, "status"), "unhandled"), "set_state not handled"); cJSON_Delete(r);

    char *b = make_body(1000);
    uint32_t crc = script_crc32(b, 1000);
    r = cmd(put_msg(b, 1000, 0, crc));
    TCHECK(!strcmp(str(r, "status"), "applied") && num(r, "received") == 384 && !cJSON_GetObjectItem(r, "staged"),
           "seq 0: applied, received 384, not staged (%s)", str(r, "error")); cJSON_Delete(r);
    r = cmd(put_msg(b, 1000, 1, crc));
    TCHECK(!strcmp(str(r, "status"), "applied") && num(r, "received") == 768, "seq 1: 768"); cJSON_Delete(r);
    /* Save before the end: no upload staged. */
    const char *err = NULL;
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "SAVE before the last chunk: no_upload");
    r = cmd(put_msg(b, 1000, 2, crc));
    TCHECK(!strcmp(str(r, "status"), "applied") && num(r, "received") == 1000 &&
           cJSON_IsTrue(cJSON_GetObjectItem(r, "staged")), "seq 2: staged (%s)", str(r, "error")); cJSON_Delete(r);
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && DP_REF(Script_Size) == 0 &&
           !strcmp(DP_REF(Script_Error), "no_upload"), "nothing stored yet (ERROR no_upload from the early SAVE)");
    TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err), "Script_Command 1 (%s)", err ? err : "ok");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED && DP_REF(Script_Size) == 1000 && DP_REF(Script_CRC) == crc,
           "STORED, size 1000, CRC matches");
    char back[SCRIPT_MAX_BYTES + 1];
    TCHECK(scripting_read(back, sizeof back) == 1000 && !memcmp(back, b, 1000), "body stored identically");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "second SAVE: staging consumed");

    /* Error answers. */
    r = cmd(put_msg(b, 1000, 1, crc));
    TCHECK(!strcmp(str(r, "status"), "rejected") && !strcmp(str(r, "error"), "seq_mismatch"), "seq 1 without start: seq_mismatch"); cJSON_Delete(r);
    r = cmd(put_msg(b, 1000, 0, crc ^ 5u)); cJSON_Delete(r);
    r = cmd(put_msg(b, 1000, 1, crc ^ 5u)); cJSON_Delete(r);
    r = cmd(put_msg(b, 1000, 2, crc ^ 5u));
    TCHECK(!strcmp(str(r, "status"), "rejected") && !strcmp(str(r, "error"), "crc_mismatch"), "crc_mismatch"); cJSON_Delete(r);
    TCHECK(DP_REF(Script_Size) == 1000, "stored script untouched");
    m = put_msg(b, 1000, 0, crc); cJSON_DeleteItemFromObject(m, "data");
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "bad_request"), "data missing: bad_request"); cJSON_Delete(r);
    m = put_msg(b, 1000, 0, crc); cJSON_ReplaceItemInObject(m, "seq", cJSON_CreateString("0"));
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "bad_request"), "seq as string: bad_request"); cJSON_Delete(r);
    m = put_msg(b, 1000, 0, crc); cJSON_ReplaceItemInObject(m, "size", cJSON_CreateNumber(5000));
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "too_large"), "size 5000 > NVS tier 4096: too_large"); cJSON_Delete(r);
    m = put_msg(b, 1000, 0, crc); cJSON_ReplaceItemInObject(m, "size", cJSON_CreateNumber(20000));
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "too_large"), "size 20000: too_large"); cJSON_Delete(r);
    m = put_msg(b, 1000, 0, crc); cJSON_ReplaceItemInObject(m, "data", cJSON_CreateString("Zm9v"));
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "chunk_size"), "chunk too short: chunk_size"); cJSON_Delete(r);
    /* Reset discards an open transfer. */
    r = cmd(put_msg(b, 1000, 0, crc)); cJSON_Delete(r);
    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err), "reset");
    r = cmd(put_msg(b, 1000, 1, crc));
    TCHECK(!strcmp(str(r, "error"), "seq_mismatch"), "after reset: transfer gone"); cJSON_Delete(r);
    /* Single-chunk script, save + activate through the runner mock. */
    const char *s1 = "function tick() {}";
    r = cmd(put_msg(s1, strlen(s1), 0, script_crc32(s1, strlen(s1))));
    TCHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "staged")), "1 chunk staged at once"); cJSON_Delete(r);
    TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err) && scripting_command(SCRIPT_CMD_ACTIVATE, &err) &&
           scripting_state_get() == SCRIPT_STATE_ACTIVE && !strcmp(g_runner_mock.last_body, s1),
           "save + activate -> runner got the body");
    free(b);
}

static void suite_get(void)
{
    fresh();
    cJSON *r = cmd(get_msg(-1));
    TCHECK(!strcmp(str(r, "status"), "rejected") && !strcmp(str(r, "error"), "no_script"), "get without script: no_script"); cJSON_Delete(r);
    char *b = make_body(1000);
    const char *err = NULL;
    TCHECK(scripting_save(b, 1000, &err), "save 1000 B");
    char got[SCRIPT_MAX_BYTES + 1]; size_t n = 0;
    uint8_t raw[SCRIPT_CHUNK_RAW];
    for (int seq = 0; seq < 3; seq++) {
        r = cmd(get_msg(seq));
        TCHECK(!strcmp(str(r, "status"), "applied") && num(r, "seq") == seq && num(r, "total") == 3 &&
               num(r, "size") == 1000 && (uint32_t)num(r, "crc") == script_crc32(b, 1000), "get seq %d header", seq);
        size_t d = script_b64_decode(str(r, "data"), strlen(str(r, "data")), raw, sizeof raw);
        TCHECK(d == (seq < 2 ? 384u : 232u), "get seq %d: %zu B", seq, d);
        memcpy(got + n, raw, d); n += d;
        cJSON_Delete(r);
    }
    TCHECK(n == 1000 && !memcmp(got, b, 1000), "download identical");
    r = cmd(get_msg(3));
    TCHECK(!strcmp(str(r, "error"), "bad_request"), "seq 3: bad_request"); cJSON_Delete(r);
    /* Without seq -> chunk 0. */
    r = cmd(get_msg(-1));
    TCHECK(num(r, "seq") == 0 && strlen(str(r, "data")) == 512, "without seq: chunk 0 with 512 characters"); cJSON_Delete(r);
    /* Round trip put(get()) on 4096 B. */
    free(b); b = make_body(SCRIPT_NVS_MAX_BYTES);
    TCHECK(scripting_save(b, SCRIPT_NVS_MAX_BYTES, &err), "save 4096 (NVS tier)");
    r = cmd(get_msg(10));
    TCHECK(num(r, "total") == 11 && strlen(str(r, "data")) == 344, "4096: 11 chunks, last one 344 characters"); cJSON_Delete(r);
    free(b);
}

static void suite_partition_tier(void)
{
    nvs_mock_reset(); part_mock_reset(1);
    dp_identity_t id = { 1, "test", "0.0.0", 0 };
    dp_init(&id);
    TCHECK(scripting_init() && script_store_has_partition(), "partition tier active");
    script_proto_abort();
    const char *err; scripting_command(SCRIPT_CMD_RESET, &err);
    /* 6000 B (> NVS limit) up in 16 chunks, save, back in 16 chunks. */
    char *b = make_body(6000);
    uint32_t crc = script_crc32(b, 6000);
    cJSON *r = NULL; bool ok = true;
    for (uint16_t seq = 0; seq < 16 && ok; seq++) {
        r = cmd(put_msg(b, 6000, seq, crc));
        ok = !strcmp(str(r, "status"), "applied");
        if (seq < 15) cJSON_Delete(r);
    }
    TCHECK(ok && cJSON_IsTrue(cJSON_GetObjectItem(r, "staged")), "16 chunks applied, staged (%s)", str(r, "error")); cJSON_Delete(r);
    TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err) && DP_REF(Script_Size) == 6000 && DP_REF(Script_CRC) == crc, "save 6000 B");
    static char got[SCRIPT_MAX_BYTES]; size_t n = 0; uint8_t raw[SCRIPT_CHUNK_RAW];
    for (int seq = 0; seq < 16; seq++) {
        r = cmd(get_msg(seq));
        size_t d = script_b64_decode(str(r, "data"), strlen(str(r, "data")), raw, sizeof raw);
        memcpy(got + n, raw, d); n += d;
        cJSON_Delete(r);
    }
    TCHECK(n == 6000 && !memcmp(got, b, 6000), "download 6000 B identical");
    r = cmd(put_msg(b, 6000, 0, crc)); cJSON_Delete(r);
    cJSON *m = put_msg(b, 6000, 0, crc); cJSON_ReplaceItemInObject(m, "size", cJSON_CreateNumber(SCRIPT_MAX_BYTES + 1));
    cJSON_ReplaceItemInObject(m, "total", cJSON_CreateNumber(43));
    r = cmd(m); TCHECK(!strcmp(str(r, "error"), "too_large"), "16385: too_large"); cJSON_Delete(r);
    free(b);
}

int main(void)
{
    suite_put();
    suite_get();
    suite_partition_tier();
    return tcheck_summary("test_script_proto");
}
