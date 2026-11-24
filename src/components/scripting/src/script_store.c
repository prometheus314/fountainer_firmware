// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_store — see script_store.h. Partition tier (two slots) with the
 * NVS-blob tier as fallback and one-time migration source.
 */
#include "script_store.h"

#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"
#include "nvs.h"

#define KEY_BODY   "body"
#define KEY_META   "meta"
#define META_MAGIC 0x53435231u   /* "SCR1" (NVS meta blob)      */
#define HDR_MAGIC  0x53435232u   /* "SCR2" (partition slot hdr) */
#define COPY_BUF   256u          /* staging buffer for flash copies */

/* On-flash layout of the NVS meta blob (explicit widths, no padding games). */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t size;
    uint8_t  active;
    uint8_t  reserved;
    uint32_t crc;
} meta_blob_t;

/* Slot header at the start of each partition slot (body at +SCRIPT_PART_HDR_AREA). */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;        /* generation: the higher one is the live slot */
    uint32_t size;       /* body bytes                                  */
    uint32_t crc;        /* CRC-32 of the body                          */
    uint8_t  active;     /* 1 = marked for execution                    */
    uint8_t  rsv[3];
    uint32_t hcrc;       /* CRC-32 over the 20 bytes above              */
} part_hdr_t;

static script_meta_t          s_meta;      /* cached copy; size 0 = empty */
static const esp_partition_t *s_pstPart;   /* NULL = NVS tier             */
static uint32_t               s_ulSlot;    /* slot size (partition / 2)   */
static int                    s_iCur = -1; /* live slot 0/1, -1 = empty   */
static uint32_t               s_ulSeq;     /* generation of the live slot */

/* script_crc32 — reflected CRC-32 (poly 0xEDB88320), bitwise, no table.
 *
 * 4 KB cost ~0.3 ms on the S3 — fine for save/read, and it keeps the module
 * free of a 1 KB lookup table. Test vector: "123456789" -> 0xCBF43926.
 * crc32_update continues a CRC over the next block (streamed flash reads;
 * crc = 0 starts a new one).
 * Called by: part_body_crc, script_crc32
 */
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* script_crc32 — see header; one-shot form of crc32_update.
 * Called by: save/read paths, script_chunks, selftest, host tests
 */
uint32_t script_crc32(const void *data, size_t len)
{
    return crc32_update(0, (const uint8_t *)data, len);
}

/* ====================================================================== */
/* Tier 1: NVS                                                            */
/* ====================================================================== */

/* nvs_meta_write — persist a meta_blob_t (+ commit).
 * Called by: nvs_save, nvs_set_active
 */
static bool nvs_meta_write(nvs_handle_t h, const script_meta_t *m)
{
    meta_blob_t b = { META_MAGIC, m->size, (uint8_t)(m->active ? 1 : 0), 0, m->crc };
    if (nvs_set_blob(h, KEY_META, &b, sizeof b) != ESP_OK) return false;
    return nvs_commit(h) == ESP_OK;
}

/* nvs_meta_load — meta blob into *m (size 0 when missing/invalid).
 * Returns false only when NVS cannot be opened.
 * Called by: script_store_init, migrate_from_nvs
 */
static bool nvs_meta_load(script_meta_t *m)
{
    memset(m, 0, sizeof *m);
    nvs_handle_t h;
    if (nvs_open(SCRIPT_STORE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    meta_blob_t b;
    size_t len = sizeof b;
    if (nvs_get_blob(h, KEY_META, &b, &len) == ESP_OK && len == sizeof b &&
        b.magic == META_MAGIC && b.size > 0 && b.size <= SCRIPT_NVS_MAX_BYTES) {
        m->size   = b.size;
        m->crc    = b.crc;
        m->active = b.active != 0;
    }
    nvs_close(h);
    return true;
}

/* nvs_save — body, then meta (active = false). See the header comment on
 * torn writes.
 * Called by: script_store_save
 */
static bool nvs_save(const char *body, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(SCRIPT_STORE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, KEY_BODY, body, len) == ESP_OK;
    if (ok) {
        script_meta_t m = { (uint16_t)len, script_crc32(body, len), false };
        ok = nvs_meta_write(h, &m);
        if (ok) s_meta = m;
    }
    nvs_close(h);
    return ok;
}

/* nvs_set_active — rewrite the meta with the new flag.
 * Called by: script_store_set_active
 */
static bool nvs_set_active(bool active)
{
    nvs_handle_t h;
    if (nvs_open(SCRIPT_STORE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    script_meta_t m = s_meta;
    m.active = active;
    bool ok = nvs_meta_write(h, &m);
    if (ok) s_meta = m;
    nvs_close(h);
    return ok;
}

/* nvs_erase — remove both keys; NOT_FOUND counts as success. Meta first, so
 * a torn erase never leaves a valid meta.
 * Called by: script_store_erase, migrate_from_nvs
 */
static bool nvs_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(SCRIPT_STORE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e1 = nvs_erase_key(h, KEY_META);
    esp_err_t e2 = nvs_erase_key(h, KEY_BODY);
    bool ok = (e1 == ESP_OK || e1 == ESP_ERR_NVS_NOT_FOUND) &&
              (e2 == ESP_OK || e2 == ESP_ERR_NVS_NOT_FOUND);
    if (ok) ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* nvs_read — whole body (per meta `m`) into dst, CRC-checked, NUL-terminated.
 * Called by: script_store_read, script_store_read_range, migrate_from_nvs
 */
static int nvs_read(const script_meta_t *m, char *dst, size_t cap)
{
    if (m->size == 0 || (size_t)m->size + 1 > cap) return -1;
    nvs_handle_t h;
    if (nvs_open(SCRIPT_STORE_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = cap - 1;
    esp_err_t e = nvs_get_blob(h, KEY_BODY, dst, &len);
    nvs_close(h);
    if (e != ESP_OK || len != m->size) return -1;
    if (script_crc32(dst, len) != m->crc) return -1;
    dst[len] = '\0';
    return (int)len;
}

/* ====================================================================== */
/* Tier 2: partition                                                      */
/* ====================================================================== */

/* part_max — body capacity of one slot (bounded by SCRIPT_MAX_BYTES).
 * Called by: script_store_max_bytes, part_hdr_load
 */
static size_t part_max(void)
{
    size_t cap = s_ulSlot > SCRIPT_PART_HDR_AREA ? s_ulSlot - SCRIPT_PART_HDR_AREA : 0;
    return cap < SCRIPT_MAX_BYTES ? cap : SCRIPT_MAX_BYTES;
}

/* slot_body_off — partition offset of slot `slot`'s body (behind the header).
 * Called by: part_body_crc, part_write_slot, script_store_read(_range)
 */
static uint32_t slot_body_off(int slot)
{
    return (uint32_t)slot * s_ulSlot + SCRIPT_PART_HDR_AREA;
}

/* part_body_crc — streamed CRC-32 of slot `slot`'s body of `size` bytes.
 * Called by: part_hdr_load (init validation), part_write_slot (read-back)
 * Calls: esp_partition_read, crc32_update
 */
static bool part_body_crc(int slot, size_t size, uint32_t *crc_out)
{
    uint8_t buf[COPY_BUF];
    uint32_t off = slot_body_off(slot);
    uint32_t crc = 0;
    for (size_t done = 0; done < size; ) {
        size_t n = size - done; if (n > sizeof buf) n = sizeof buf;
        if (esp_partition_read(s_pstPart, off + done, buf, n) != ESP_OK) return false;
        crc = crc32_update(crc, buf, n);
        done += n;
    }
    *crc_out = crc;
    return true;
}

/* part_hdr_load — read + validate slot `slot`'s header (magic, hcrc, size,
 * body CRC). false when the slot is empty/invalid.
 * Called by: script_store_init
 * Calls: esp_partition_read, script_crc32, part_body_crc
 */
static bool part_hdr_load(int slot, part_hdr_t *h)
{
    if (esp_partition_read(s_pstPart, (uint32_t)slot * s_ulSlot, h, sizeof *h) != ESP_OK) return false;
    if (h->magic != HDR_MAGIC) return false;
    if (script_crc32(h, offsetof(part_hdr_t, hcrc)) != h->hcrc) return false;
    if (h->size == 0 || h->size > part_max()) return false;
    uint32_t crc;
    if (!part_body_crc(slot, h->size, &crc) || crc != h->crc) return false;
    return true;
}

/* part_write_padded — write `len` bytes at `off` through a 0xFF-padded
 * staging buffer (4-byte multiples, source may be any heap/flash pointer).
 * Called by: part_write_slot
 * Calls: esp_partition_write
 */
static bool part_write_padded(uint32_t off, const uint8_t *src, size_t len)
{
    uint8_t buf[COPY_BUF];
    for (size_t done = 0; done < len; ) {
        size_t n = len - done; if (n > sizeof buf) n = sizeof buf;
        memset(buf, 0xFF, sizeof buf);
        memcpy(buf, src + done, n);
        size_t w = (n + 3u) & ~(size_t)3u;
        if (esp_partition_write(s_pstPart, off + done, buf, w) != ESP_OK) return false;
        done += n;
    }
    return true;
}

/* part_write_slot — erase the non-live slot, write body (from RAM or copied
 * from the live slot when `body` is NULL), verify by read-back CRC, then
 * write the header with seq = live + 1. On success the new slot is live.
 * Called by: script_store_save, script_store_set_active
 * Calls: esp_partition_erase_range, part_write_padded, esp_partition_read,
 *        part_body_crc, esp_partition_write
 */
static bool part_write_slot(const char *body, size_t len, uint32_t crc, bool active)
{
    int target = (s_iCur == 0) ? 1 : 0;
    uint32_t base = (uint32_t)target * s_ulSlot;
    if (esp_partition_erase_range(s_pstPart, base, s_ulSlot) != ESP_OK) return false;
    if (body) {
        if (!part_write_padded(base + SCRIPT_PART_HDR_AREA, (const uint8_t *)body, len)) return false;
    } else {                                       /* copy live slot -> target */
        if (s_iCur < 0) return false;
        uint8_t buf[COPY_BUF];
        uint32_t src = slot_body_off(s_iCur);
        for (size_t done = 0; done < len; ) {
            size_t n = len - done; if (n > sizeof buf) n = sizeof buf;
            if (esp_partition_read(s_pstPart, src + done, buf, n) != ESP_OK) return false;
            if (!part_write_padded(base + SCRIPT_PART_HDR_AREA + done, buf, n)) return false;
            done += n;
        }
    }
    uint32_t rb;
    if (!part_body_crc(target, len, &rb) || rb != crc) return false;   /* read-back */
    part_hdr_t h = { HDR_MAGIC, s_ulSeq + 1u, (uint32_t)len, crc, (uint8_t)(active ? 1 : 0), {0, 0, 0}, 0 };
    h.hcrc = script_crc32(&h, offsetof(part_hdr_t, hcrc));
    if (esp_partition_write(s_pstPart, base, &h, sizeof h) != ESP_OK) return false;
    s_iCur = target;
    s_ulSeq = h.seq;
    s_meta.size = (uint16_t)len; s_meta.crc = crc; s_meta.active = active;
    return true;
}

/* part_erase — invalidate both slots (first sector each); the store is empty.
 * Called by: script_store_erase
 * Calls: esp_partition_erase_range
 */
static bool part_erase(void)
{
    for (int slot = 0; slot < 2; slot++)
        if (esp_partition_erase_range(s_pstPart, (uint32_t)slot * s_ulSlot, 4096) != ESP_OK) return false;
    s_iCur = -1; s_ulSeq = 0;
    memset(&s_meta, 0, sizeof s_meta);
    return true;
}

/* migrate_from_nvs — first boot with a partition: move a tier-1 script
 * (incl. active flag) into slot 0, then drop the NVS keys. Nothing to do
 * when NVS holds no valid script.
 * Called by: script_store_init
 * Calls: nvs_meta_load, nvs_read, part_write_slot, nvs_erase
 */
static void migrate_from_nvs(void)
{
    script_meta_t m;
    if (!nvs_meta_load(&m) || m.size == 0) return;
    char *body = malloc((size_t)m.size + 1u);
    if (!body) return;
    if (nvs_read(&m, body, (size_t)m.size + 1u) == (int)m.size &&
        part_write_slot(body, m.size, m.crc, m.active))
        nvs_erase();
    free(body);
}

/* ====================================================================== */
/* Public API                                                             */
/* ====================================================================== */

/* script_store_init — see header.
 * Called by: scripting_init
 * Calls: esp_partition_find_first, part_hdr_load, migrate_from_nvs, nvs_meta_load
 */
bool script_store_init(void)
{
    memset(&s_meta, 0, sizeof s_meta);
    s_iCur = -1; s_ulSeq = 0;
    s_pstPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, SCRIPT_PART_SUBTYPE, SCRIPT_PART_LABEL);
    if (s_pstPart && s_pstPart->size >= 2u * 4096u) {
        s_ulSlot = (s_pstPart->size / 2u) & ~4095u;
        part_hdr_t h[2]; bool ok[2];
        for (int i = 0; i < 2; i++) ok[i] = part_hdr_load(i, &h[i]);
        if (ok[0] || ok[1]) {
            int live = (ok[0] && ok[1]) ? (h[0].seq >= h[1].seq ? 0 : 1) : (ok[0] ? 0 : 1);
            s_iCur = live; s_ulSeq = h[live].seq;
            s_meta.size = (uint16_t)h[live].size; s_meta.crc = h[live].crc;
            s_meta.active = h[live].active != 0;
        } else {
            migrate_from_nvs();
        }
        return true;
    }
    s_pstPart = NULL;
    return nvs_meta_load(&s_meta);
}

/* script_store_has_partition / _max_bytes / _meta_get — plain accessors.
 *
 * Storage tier in use (script partition or NVS fallback), the largest body
 * that tier accepts, and a copy of the cached metadata (size, CRC, active
 * flag). The caller serialises against writers (scripting mutex).
 * Called by: scripting.c, script_proto.c, web_server.c
 */
bool   script_store_has_partition(void) { return s_pstPart != NULL; }
size_t script_store_max_bytes(void)     { return s_pstPart ? part_max() : SCRIPT_NVS_MAX_BYTES; }
void   script_store_meta_get(script_meta_t *out) { *out = s_meta; }

/* script_store_save — see header.
 * Called by: scripting_save
 * Calls: part_write_slot / nvs_save
 */
bool script_store_save(const char *body, size_t len, script_meta_t *out)
{
    bool ok = false;
    if (body && len > 0 && len <= script_store_max_bytes()) {
        if (s_pstPart) ok = part_write_slot(body, len, script_crc32(body, len), false);
        else           ok = nvs_save(body, len);
    }
    if (out) *out = s_meta;
    return ok;
}

/* script_store_set_active — see header.
 * Called by: scripting_command (activate / stop)
 * Calls: part_write_slot (copy) / nvs_set_active
 */
bool script_store_set_active(bool active, script_meta_t *out)
{
    bool ok = false;
    if (s_meta.size > 0) {
        if (s_meta.active == active) ok = true;
        else if (s_pstPart)          ok = part_write_slot(NULL, s_meta.size, s_meta.crc, active);
        else                         ok = nvs_set_active(active);
    }
    if (out) *out = s_meta;
    return ok;
}

/* script_store_erase — see header.
 * Called by: scripting_command (reset)
 * Calls: part_erase / nvs_erase
 */
bool script_store_erase(script_meta_t *out)
{
    bool ok;
    if (s_pstPart) ok = part_erase();
    else {
        ok = nvs_erase();
        if (ok) memset(&s_meta, 0, sizeof s_meta);
    }
    if (out) *out = s_meta;
    return ok;
}

/* script_store_read — see header.
 * Called by: scripting_read, engine_start, migrate (NVS path)
 * Calls: esp_partition_read / nvs_read
 */
int script_store_read(char *dst, size_t cap)
{
    if (!dst || cap == 0) return -1;
    if (s_meta.size == 0 || (size_t)s_meta.size + 1 > cap) return -1;
    if (!s_pstPart) return nvs_read(&s_meta, dst, cap);
    if (s_iCur < 0) return -1;
    if (esp_partition_read(s_pstPart, slot_body_off(s_iCur), dst, s_meta.size) != ESP_OK) return -1;
    if (script_crc32(dst, s_meta.size) != s_meta.crc) return -1;
    dst[s_meta.size] = '\0';
    return (int)s_meta.size;
}

/* script_store_read_range — see header.
 * Called by: script_proto (script_get chunks), web_ui GET /api/script
 * Calls: esp_partition_read / nvs_read
 */
int script_store_read_range(char *dst, size_t off, size_t len)
{
    if (!dst || s_meta.size == 0 || off > s_meta.size || len > (size_t)s_meta.size - off) return -1;
    if (len == 0) return 0;
    if (s_pstPart) {
        if (s_iCur < 0) return -1;
        return esp_partition_read(s_pstPart, slot_body_off(s_iCur) + off, dst, len) == ESP_OK ? (int)len : -1;
    }
    char *tmp = malloc((size_t)s_meta.size + 1u);
    if (!tmp) return -1;
    int n = nvs_read(&s_meta, tmp, (size_t)s_meta.size + 1u);
    if (n == (int)s_meta.size) memcpy(dst, tmp + off, len);
    free(tmp);
    return n == (int)s_meta.size ? (int)len : -1;
}
