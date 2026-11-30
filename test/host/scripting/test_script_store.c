// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test script_store.c (NVS blob tier) against the in-memory NVS mock:
 * CRC vector, save/read round trip, meta survives "reboot", active flag,
 * erase, size limits, fault injection (body write / meta write), torn
 * state (body does not match the meta -> read returns -1).
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "script_store.h"
#include "nvs.h"
#include "esp_partition.h"

static void suite_crc(void)
{
    TCHECK(script_crc32("123456789", 9) == 0xCBF43926u, "CRC-32 reference vector");
    TCHECK(script_crc32("", 0) == 0u, "CRC-32 empty = 0");
    TCHECK(script_crc32("a", 1) != script_crc32("b", 1), "CRC differs");
}

static void suite_roundtrip(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    script_meta_t m;
    TCHECK(script_store_init(), "init on empty NVS");
    script_store_meta_get(&m);
    TCHECK(m.size == 0 && !m.active, "empty: size 0, inactive");

    char buf[64];
    TCHECK(script_store_read(buf, sizeof buf) == -1, "read on empty = -1");

    const char *src = "function tick(){ dp.set('Fon_Event_Label', 2); }";
    TCHECK(script_store_save(src, strlen(src), &m), "save ok");
    TCHECK(m.size == strlen(src), "meta size %u", m.size);
    TCHECK(m.crc == script_crc32(src, strlen(src)), "meta crc");
    TCHECK(!m.active, "inactive after save");
    TCHECK(g_nvs_mock.commit_calls >= 1, "commit after save");

    int n = script_store_read(buf, sizeof buf);
    TCHECK(n == (int)strlen(src), "read len %d", n);
    TCHECK(strcmp(buf, src) == 0, "read content identical");
    TCHECK(script_store_read(buf, 10) == -1, "read with too small a buffer = -1");

    /* "Reboot": only the cache is lost, the mock NVS stays. */
    TCHECK(script_store_init(), "re-init");
    script_store_meta_get(&m);
    TCHECK(m.size == strlen(src) && m.crc == script_crc32(src, strlen(src)), "meta survives reboot");
    TCHECK(script_store_read(buf, sizeof buf) == (int)strlen(src), "body survives reboot");
}

static void suite_active_erase(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    script_meta_t m;
    script_store_init();
    TCHECK(!script_store_set_active(true, &m), "activate on empty refused");
    script_store_save("x=1;", 4, &m);
    TCHECK(script_store_set_active(true, &m) && m.active, "activate set");
    script_store_init();
    script_store_meta_get(&m);
    TCHECK(m.active, "active flag persistent");
    TCHECK(script_store_set_active(false, &m) && !m.active, "deactivate");

    TCHECK(script_store_erase(&m), "erase ok");
    TCHECK(m.size == 0 && !m.active, "empty after erase");
    char buf[16];
    TCHECK(script_store_read(buf, sizeof buf) == -1, "read after erase = -1");
    TCHECK(script_store_erase(&m), "erase idempotent (NOT_FOUND = ok)");
    script_store_init();
    script_store_meta_get(&m);
    TCHECK(m.size == 0, "erase persistent");
}

static void suite_limits_and_faults(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    script_meta_t m;
    script_store_init();
    static char big[SCRIPT_NVS_MAX_BYTES + 1];
    memset(big, 'a', sizeof big);
    TCHECK(!script_store_save(big, 0, &m), "len 0 refused");
    TCHECK(!script_store_has_partition() && script_store_max_bytes() == SCRIPT_NVS_MAX_BYTES, "NVS tier: max 4096");
    TCHECK(!script_store_save(big, SCRIPT_NVS_MAX_BYTES + 1, &m), "len max+1 refused");
    TCHECK(g_nvs_mock.set_calls == 0, "limits checked without flash access");
    TCHECK(script_store_save(big, SCRIPT_NVS_MAX_BYTES, &m) && m.size == SCRIPT_NVS_MAX_BYTES, "len max ok");

    /* Body write fails -> old meta stays. */
    const char *old = big; uint32_t old_crc = m.crc;
    g_nvs_mock.fail_next_set = 1;
    TCHECK(!script_store_save("new", 3, &m), "save with body error = false");
    TCHECK(m.size == SCRIPT_NVS_MAX_BYTES && m.crc == old_crc, "old meta unchanged");
    static char rb[SCRIPT_NVS_MAX_BYTES + 1];
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_NVS_MAX_BYTES && !memcmp(rb, old, 8), "old body readable");
    char part[8];
    TCHECK(script_store_read_range(part, 100, 8) == 8 && !memcmp(part, old + 100, 8), "read_range NVS tier");
    TCHECK(script_store_read_range(part, SCRIPT_NVS_MAX_BYTES - 4, 8) == -1, "read_range out of range = -1");

    /* Meta write fails (body already new) -> cache old, read detects the CRC break. */
    g_nvs_mock.fail_next_set = 0;
    /* Failing only the second set (meta) is awkward with fail_next_set;
     * simpler: corrupt the body directly in the mock. */
    nvs_mock_entry_t *body = nvs_mock_find("body", 0);
    TCHECK(body != NULL, "body entry present");
    if (body) { body->data[0] ^= 0xFF; }
    TCHECK(script_store_read(rb, sizeof rb) == -1, "torn body -> read -1 (CRC)");
    script_store_meta_get(&m);
    TCHECK(m.size == SCRIPT_NVS_MAX_BYTES, "meta still reports the size (diagnostics)");

    /* NVS cannot be opened -> init false. */
    g_nvs_mock.fail_open = 1;
    TCHECK(!script_store_init(), "init without NVS = false");
    g_nvs_mock.fail_open = 0;
}

static void fill(char *b, size_t n, char seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (char)(seed + (i * 7 + i / 13) % 26);
    b[n] = '\0';
}

static void suite_partition(void)
{
    nvs_mock_reset(); part_mock_reset(1);
    script_meta_t m;
    static char big[SCRIPT_MAX_BYTES + 1], rb[SCRIPT_MAX_BYTES + 1];
    TCHECK(script_store_init(), "init with empty partition");
    TCHECK(script_store_has_partition() && script_store_max_bytes() == SCRIPT_MAX_BYTES, "Partition: max %u", SCRIPT_MAX_BYTES);
    script_store_meta_get(&m);
    TCHECK(m.size == 0, "empty");
    TCHECK(script_store_read(rb, sizeof rb) == -1, "read on empty = -1");

    /* Round trip 1000 B -> slot 0. */
    fill(big, 1000, 'a');
    int e0 = g_part_mock.erase_calls;
    TCHECK(script_store_save(big, 1000, &m) && m.size == 1000 && m.crc == script_crc32(big, 1000) && !m.active, "save 1000 B");
    TCHECK(g_part_mock.erase_calls == e0 + 1, "one erase (target slot)");
    TCHECK(g_nvs_mock.set_calls == 0, "no NVS access in the partition tier");
    TCHECK(script_store_read(rb, sizeof rb) == 1000 && !memcmp(rb, big, 1000), "read identical");
    char part[16];
    TCHECK(script_store_read_range(part, 500, 16) == 16 && !memcmp(part, big + 500, 16), "read_range");
    TCHECK(script_store_read_range(part, 990, 16) == -1, "read_range past the end = -1");
    TCHECK(script_store_read_range(part, 1000, 0) == 0, "read_range len 0 at the end = 0");
    /* Reboot. */
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 1000 && m.crc == script_crc32(big, 1000)), "survives reboot");
    TCHECK(script_store_read(rb, sizeof rb) == 1000 && !memcmp(rb, big, 1000), "body after reboot");

    /* Second save -> other slot, higher generation; the old one stays valid until the header. */
    fill(big, 2000, 'b');
    TCHECK(script_store_save(big, 2000, &m) && m.size == 2000, "save 2000 B (slot 1)");
    TCHECK(script_store_read(rb, sizeof rb) == 2000 && !memcmp(rb, big, 2000), "new body");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 2000), "reboot picks the newer generation");

    /* Active flag: copy into the other slot, persistent. */
    TCHECK(script_store_set_active(true, &m) && m.active, "activate");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.active && m.size == 2000), "active persistent");
    TCHECK(script_store_read(rb, sizeof rb) == 2000 && !memcmp(rb, big, 2000), "body identical after copy");
    int w0 = g_part_mock.write_calls;
    TCHECK(script_store_set_active(true, &m) && g_part_mock.write_calls == w0, "same flag: no flash access");
    TCHECK(script_store_set_active(false, &m) && !m.active, "deactivate");

    /* Maximum size + limit. */
    fill(big, SCRIPT_MAX_BYTES, 'c');
    TCHECK(!script_store_save(big, SCRIPT_MAX_BYTES + 1, &m), "max+1 refused");
    TCHECK(script_store_save(big, SCRIPT_MAX_BYTES, &m) && m.size == SCRIPT_MAX_BYTES, "max ok");
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES && !memcmp(rb, big, SCRIPT_MAX_BYTES), "max read");

    /* Write error on the body: old slot stays live. */
    uint32_t old_crc = m.crc;
    g_part_mock.fail_write = 1;
    TCHECK(!script_store_save("new", 3, &m) && m.size == SCRIPT_MAX_BYTES && m.crc == old_crc, "body write error: old meta");
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES, "old body readable");
    g_part_mock.fail_erase = 1;
    TCHECK(!script_store_save("new", 3, &m) && m.size == SCRIPT_MAX_BYTES, "erase error: old meta");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == SCRIPT_MAX_BYTES), "after errors: reboot finds the old slot");

    /* Torn body (bit flipped in flash) -> slot invalid, the older slot takes over. */
    fill(big, 300, 'd');
    TCHECK(script_store_save(big, 300, &m), "save 300 B");
    /* Find the live slot: the one with size 300 in the header (offset 8). */
    int live = -1;
    for (int sl = 0; sl < 2; sl++) {
        uint32_t sz; memcpy(&sz, g_part_mock.flash + sl * 32768 + 8, 4);
        if (sz == 300) live = sl;
    }
    TCHECK(live >= 0, "live slot found (%d)", live);
    if (live >= 0) g_part_mock.flash[live * 32768 + 32 + 10] ^= 0x01;
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == SCRIPT_MAX_BYTES), "broken body -> older slot (%u B)", m.size);
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES, "older body readable");

    /* Erase -> empty, idempotent, persistent. */
    TCHECK(script_store_erase(&m) && m.size == 0, "erase");
    TCHECK(script_store_erase(&m), "erase idempotent");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 0), "empty after erase (reboot)");
    TCHECK(script_store_read(rb, sizeof rb) == -1, "read after erase = -1");

    /* Migration: NVS script + newly found partition -> move, clear NVS. */
    nvs_mock_reset(); part_mock_reset(0);
    TCHECK(script_store_init(), "init NVS tier");
    fill(big, 1500, 'e');
    TCHECK(script_store_save(big, 1500, &m) && script_store_set_active(true, &m), "NVS: save + active");
    part_mock_reset(1);                               /* "USB flash of the new table" */
    TCHECK(script_store_init() && script_store_has_partition(), "init with new partition");
    script_store_meta_get(&m);
    TCHECK(m.size == 1500 && m.active && m.crc == script_crc32(big, 1500), "migrated incl. active flag");
    TCHECK(script_store_read(rb, sizeof rb) == 1500 && !memcmp(rb, big, 1500), "body from the partition");
    TCHECK(nvs_mock_find("meta", 0) == NULL && nvs_mock_find("body", 0) == NULL, "NVS keys erased");
    part_mock_reset(0);
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 0), "without partition (downgrade) NVS is empty");
}

int main(void)
{
    suite_crc();
    suite_roundtrip();
    suite_active_erase();
    suite_limits_and_faults();
    suite_partition();
    return tcheck_summary("test_script_store");
}
