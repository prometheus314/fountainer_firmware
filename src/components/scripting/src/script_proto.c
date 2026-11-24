// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_proto — see include/script_proto.h.
 *
 * script_put  fields: seq (0-based chunk index), total (chunk count),
 *             size (body bytes, <= SCRIPT_MAX_BYTES), crc (CRC-32 of the
 *             body), data (Base64, <= SCRIPT_CHUNK_B64 chars).
 *             result: status applied, received (bytes so far); on the last
 *             chunk staged = true (the body now waits for Script_Command 1).
 *             rejected + error: bad_request, too_large, seq_mismatch,
 *             bad_base64, chunk_size, size_mismatch, crc_mismatch, no_mem,
 *             busy, plus scripting_stage's too_large/no_mem.
 * script_get  fields: seq (chunk index, default 0).
 *             result: status applied, seq, total, size, crc, data (Base64).
 *             rejected + error: no_script, bad_request (seq >= total),
 *             no_mem, busy. Reads only the requested 384-B range (no
 *             whole-body buffer).
 *
 * One transfer at a time (static assembler under its own mutex): a seq-0
 * chunk from any session restarts it. Memory: the body buffer (<= tier
 * limit, 16 kB max) is held only between seq 0 and the last chunk, then
 * MOVES (no copy) into the staging buffer of scripting.c.
 */
#include "script_proto.h"

#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "script_chunks.h"
#include "scripting.h"

static SemaphoreHandle_t s_hLock;
static script_chunks_t   s_stRx;

/* lock / unlock — assembler mutex (WS client task vs. local worker).
 * Called by: script_proto_command, script_proto_abort
 */
static bool lock(void)   { return s_hLock && xSemaphoreTake(s_hLock, pdMS_TO_TICKS(2000)) == pdTRUE; }
static void unlock(void) { xSemaphoreGive(s_hLock); }

/* reject — status rejected + error text.
 * Called by: handle_put, handle_get
 */
static void reject(cJSON *result_out, const char *err)
{
    cJSON_AddStringToObject(result_out, "status", "rejected");
    cJSON_AddStringToObject(result_out, "error", err ? err : "script_failed");
}

/* num_field — non-negative integer field (0 when absent); false when the
 * field is present but not a number / negative / above `max`.
 * Called by: handle_put, handle_get
 */
static bool num_field(const cJSON *msg, const char *name, double max, uint32_t *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(msg, name);
    *out = 0;
    if (!it) return true;
    if (!cJSON_IsNumber(it) || it->valuedouble < 0 || it->valuedouble > max) return false;
    *out = (uint32_t)it->valuedouble;
    return true;
}

/* handle_put — one script_put chunk -> assembler -> staging on completion.
 * Called by: script_proto_command
 * Calls: script_chunks_put, script_chunks_take, scripting_stage_take
 */
static void handle_put(const cJSON *msg, cJSON *result_out)
{
    uint32_t seq, total, size, crc;
    const cJSON *pData = cJSON_GetObjectItemCaseSensitive(msg, "data");
    if (!num_field(msg, "seq", 65535, &seq) || !num_field(msg, "total", 65535, &total) ||
        !num_field(msg, "size", 1e9, &size) || !num_field(msg, "crc", 4294967295.0, &crc) ||
        !cJSON_IsString(pData) || !pData->valuestring) {
        reject(result_out, "bad_request");
        return;
    }
    if (size > script_store_max_bytes()) { reject(result_out, "too_large"); return; }
    if (!lock()) { reject(result_out, "busy"); return; }
    const char *err = NULL;
    script_chunk_result_t r = script_chunks_put(&s_stRx, (uint16_t)seq, (uint16_t)total, size, crc,
                                                pData->valuestring, strlen(pData->valuestring), &err);
    if (r == SCRIPT_CHUNK_ERR) {
        unlock();
        reject(result_out, err);
        return;
    }
    size_t received = s_stRx.received;
    bool staged = false;
    if (r == SCRIPT_CHUNK_DONE) {
        size_t len = 0;
        char *body = script_chunks_take(&s_stRx, &len);   /* buffer moves to the stage */
        staged = scripting_stage_take(body, len, &err);
    }
    unlock();
    if (r == SCRIPT_CHUNK_DONE && !staged) { reject(result_out, err); return; }
    cJSON_AddStringToObject(result_out, "status", "applied");
    cJSON_AddNumberToObject(result_out, "received", (double)received);
    if (staged) cJSON_AddBoolToObject(result_out, "staged", true);
}

/* handle_get — chunk `seq` of the stored script.
 * Called by: script_proto_command
 * Calls: script_store_meta_get, scripting_read_range, script_b64_encode
 */
static void handle_get(const cJSON *msg, cJSON *result_out)
{
    uint32_t seq;
    if (!num_field(msg, "seq", 65535, &seq)) { reject(result_out, "bad_request"); return; }
    script_meta_t m;
    script_store_meta_get(&m);
    if (m.size == 0) { reject(result_out, "no_script"); return; }
    uint16_t total = script_chunk_count(m.size);
    if (seq >= total) { reject(result_out, "bad_request"); return; }
    size_t off = (size_t)seq * SCRIPT_CHUNK_RAW;
    size_t n = m.size - off; if (n > SCRIPT_CHUNK_RAW) n = SCRIPT_CHUNK_RAW;
    char raw[SCRIPT_CHUNK_RAW];
    char *b64 = malloc(SCRIPT_CHUNK_B64 + 1u);     /* heap: the local worker task has only 6 kB stack */
    if (!b64) { reject(result_out, "no_mem"); return; }
    if (scripting_read_range(raw, off, n) != (int)n) { free(b64); reject(result_out, "busy"); return; }
    script_b64_encode((const uint8_t *)raw, n, b64, SCRIPT_CHUNK_B64 + 1u);
    cJSON_AddStringToObject(result_out, "status", "applied");
    cJSON_AddNumberToObject(result_out, "seq", (double)seq);
    cJSON_AddNumberToObject(result_out, "total", (double)total);
    cJSON_AddNumberToObject(result_out, "size", (double)m.size);
    cJSON_AddNumberToObject(result_out, "crc", (double)m.crc);
    cJSON_AddStringToObject(result_out, "data", b64);
    free(b64);
}

/* script_proto_init — see header.
 * Called by: scripting_init
 */
bool script_proto_init(void)
{
    if (!s_hLock) s_hLock = xSemaphoreCreateMutex();
    return s_hLock != NULL;
}

/* script_proto_command — see header.
 * Called by: task_com_apply_command (cloud + local), selftest, host tests
 * Calls: handle_put, handle_get
 */
bool script_proto_command(const char *cmd, const cJSON *msg, cJSON *result_out)
{
    if (!cmd || !msg || !result_out) return false;
    if (strcmp(cmd, "script_put") == 0) { handle_put(msg, result_out); return true; }
    if (strcmp(cmd, "script_get") == 0) { handle_get(msg, result_out); return true; }
    return false;
}

/* script_proto_abort — see header.
 * Called by: scripting_command (reset), tests
 */
void script_proto_abort(void)
{
    if (!lock()) return;
    script_chunks_reset(&s_stRx);
    unlock();
}
