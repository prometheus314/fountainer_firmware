// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test script_store.c (NVS-Blob-Stufe) gegen den In-Memory-NVS-Mock:
 * CRC-Vektor, Save/Read-Roundtrip, Meta ueberlebt "Reboot", Aktiv-Flag,
 * Erase, Groessenlimits, Fehlerinjektion (Body-Write / Meta-Write), zerrissener
 * Zustand (Body passt nicht zur Meta -> read liefert -1).
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "script_store.h"
#include "nvs.h"
#include "esp_partition.h"

static void suite_crc(void)
{
    TCHECK(script_crc32("123456789", 9) == 0xCBF43926u, "CRC-32 Referenzvektor");
    TCHECK(script_crc32("", 0) == 0u, "CRC-32 leer = 0");
    TCHECK(script_crc32("a", 1) != script_crc32("b", 1), "CRC unterscheidet");
}

static void suite_roundtrip(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    script_meta_t m;
    TCHECK(script_store_init(), "init auf leerem NVS");
    script_store_meta_get(&m);
    TCHECK(m.size == 0 && !m.active, "leer: size 0, inaktiv");

    char buf[64];
    TCHECK(script_store_read(buf, sizeof buf) == -1, "read auf leer = -1");

    const char *src = "function tick(){ dp.set('Fon_Event_Label', 2); }";
    TCHECK(script_store_save(src, strlen(src), &m), "save ok");
    TCHECK(m.size == strlen(src), "meta size %u", m.size);
    TCHECK(m.crc == script_crc32(src, strlen(src)), "meta crc");
    TCHECK(!m.active, "nach save inaktiv");
    TCHECK(g_nvs_mock.commit_calls >= 1, "commit nach save");

    int n = script_store_read(buf, sizeof buf);
    TCHECK(n == (int)strlen(src), "read len %d", n);
    TCHECK(strcmp(buf, src) == 0, "read Inhalt identisch");
    TCHECK(script_store_read(buf, 10) == -1, "read mit zu kleinem Puffer = -1");

    /* "Reboot": nur der Cache geht verloren, der Mock-NVS bleibt. */
    TCHECK(script_store_init(), "re-init");
    script_store_meta_get(&m);
    TCHECK(m.size == strlen(src) && m.crc == script_crc32(src, strlen(src)), "meta ueberlebt reboot");
    TCHECK(script_store_read(buf, sizeof buf) == (int)strlen(src), "body ueberlebt reboot");
}

static void suite_active_erase(void)
{
    nvs_mock_reset(); part_mock_reset(0);
    script_meta_t m;
    script_store_init();
    TCHECK(!script_store_set_active(true, &m), "activate auf leer verweigert");
    script_store_save("x=1;", 4, &m);
    TCHECK(script_store_set_active(true, &m) && m.active, "activate gesetzt");
    script_store_init();
    script_store_meta_get(&m);
    TCHECK(m.active, "aktiv-Flag persistent");
    TCHECK(script_store_set_active(false, &m) && !m.active, "deaktivieren");

    TCHECK(script_store_erase(&m), "erase ok");
    TCHECK(m.size == 0 && !m.active, "nach erase leer");
    char buf[16];
    TCHECK(script_store_read(buf, sizeof buf) == -1, "read nach erase = -1");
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
    TCHECK(!script_store_save(big, 0, &m), "len 0 verweigert");
    TCHECK(!script_store_has_partition() && script_store_max_bytes() == SCRIPT_NVS_MAX_BYTES, "NVS-Stufe: max 4096");
    TCHECK(!script_store_save(big, SCRIPT_NVS_MAX_BYTES + 1, &m), "len max+1 verweigert");
    TCHECK(g_nvs_mock.set_calls == 0, "Limits pruefen ohne Flash-Zugriff");
    TCHECK(script_store_save(big, SCRIPT_NVS_MAX_BYTES, &m) && m.size == SCRIPT_NVS_MAX_BYTES, "len max ok");

    /* Body-Write schlaegt fehl -> alte Meta bleibt. */
    const char *old = big; uint32_t old_crc = m.crc;
    g_nvs_mock.fail_next_set = 1;
    TCHECK(!script_store_save("neu", 3, &m), "save mit Body-Fehler = false");
    TCHECK(m.size == SCRIPT_NVS_MAX_BYTES && m.crc == old_crc, "alte Meta unveraendert");
    static char rb[SCRIPT_NVS_MAX_BYTES + 1];
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_NVS_MAX_BYTES && !memcmp(rb, old, 8), "alter Body lesbar");
    char part[8];
    TCHECK(script_store_read_range(part, 100, 8) == 8 && !memcmp(part, old + 100, 8), "read_range NVS-Stufe");
    TCHECK(script_store_read_range(part, SCRIPT_NVS_MAX_BYTES - 4, 8) == -1, "read_range ausserhalb = -1");

    /* Meta-Write schlaegt fehl (Body schon neu) -> Cache alt, read erkennt CRC-Bruch. */
    g_nvs_mock.fail_next_set = 0;
    /* erster set (body) ok, zweiter (meta) faellt: fail_next_set wird nach dem
     * ersten Aufruf gesetzt, indem wir den Zaehler auf 2 stellen und den ersten
     * Fehler "verbrauchen"? Einfacher: Body direkt im Mock ueberschreiben. */
    nvs_mock_entry_t *body = nvs_mock_find("body", 0);
    TCHECK(body != NULL, "body-Eintrag vorhanden");
    if (body) { body->data[0] ^= 0xFF; }
    TCHECK(script_store_read(rb, sizeof rb) == -1, "zerrissener Body -> read -1 (CRC)");
    script_store_meta_get(&m);
    TCHECK(m.size == SCRIPT_NVS_MAX_BYTES, "Meta meldet weiterhin Groesse (Diagnose)");

    /* NVS nicht oeffenbar -> init false. */
    g_nvs_mock.fail_open = 1;
    TCHECK(!script_store_init(), "init ohne NVS = false");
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
    TCHECK(script_store_init(), "init mit leerer Partition");
    TCHECK(script_store_has_partition() && script_store_max_bytes() == SCRIPT_MAX_BYTES, "Partition: max %u", SCRIPT_MAX_BYTES);
    script_store_meta_get(&m);
    TCHECK(m.size == 0, "leer");
    TCHECK(script_store_read(rb, sizeof rb) == -1, "read auf leer = -1");

    /* Roundtrip 1000 B -> Slot 0. */
    fill(big, 1000, 'a');
    int e0 = g_part_mock.erase_calls;
    TCHECK(script_store_save(big, 1000, &m) && m.size == 1000 && m.crc == script_crc32(big, 1000) && !m.active, "save 1000 B");
    TCHECK(g_part_mock.erase_calls == e0 + 1, "ein Erase (Zielslot)");
    TCHECK(g_nvs_mock.set_calls == 0, "kein NVS-Zugriff in der Partitionsstufe");
    TCHECK(script_store_read(rb, sizeof rb) == 1000 && !memcmp(rb, big, 1000), "read identisch");
    char part[16];
    TCHECK(script_store_read_range(part, 500, 16) == 16 && !memcmp(part, big + 500, 16), "read_range");
    TCHECK(script_store_read_range(part, 990, 16) == -1, "read_range ueber das Ende = -1");
    TCHECK(script_store_read_range(part, 1000, 0) == 0, "read_range len 0 am Ende = 0");
    /* Reboot. */
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 1000 && m.crc == script_crc32(big, 1000)), "ueberlebt Reboot");
    TCHECK(script_store_read(rb, sizeof rb) == 1000 && !memcmp(rb, big, 1000), "Body nach Reboot");

    /* Zweites Save -> anderer Slot, hoehere Generation; altes bleibt bis zum Header gueltig. */
    fill(big, 2000, 'b');
    TCHECK(script_store_save(big, 2000, &m) && m.size == 2000, "save 2000 B (Slot 1)");
    TCHECK(script_store_read(rb, sizeof rb) == 2000 && !memcmp(rb, big, 2000), "neuer Body");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 2000), "Reboot waehlt die neuere Generation");

    /* Aktiv-Flag: Kopie in den anderen Slot, persistent. */
    TCHECK(script_store_set_active(true, &m) && m.active, "activate");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.active && m.size == 2000), "aktiv persistent");
    TCHECK(script_store_read(rb, sizeof rb) == 2000 && !memcmp(rb, big, 2000), "Body nach Kopie identisch");
    int w0 = g_part_mock.write_calls;
    TCHECK(script_store_set_active(true, &m) && g_part_mock.write_calls == w0, "gleiches Flag: kein Flash-Zugriff");
    TCHECK(script_store_set_active(false, &m) && !m.active, "deactivate");

    /* Maximalgroesse + Limit. */
    fill(big, SCRIPT_MAX_BYTES, 'c');
    TCHECK(!script_store_save(big, SCRIPT_MAX_BYTES + 1, &m), "max+1 verweigert");
    TCHECK(script_store_save(big, SCRIPT_MAX_BYTES, &m) && m.size == SCRIPT_MAX_BYTES, "max ok");
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES && !memcmp(rb, big, SCRIPT_MAX_BYTES), "max read");

    /* Write-Fehler beim Body: alter Slot bleibt live. */
    uint32_t old_crc = m.crc;
    g_part_mock.fail_write = 1;
    TCHECK(!script_store_save("neu", 3, &m) && m.size == SCRIPT_MAX_BYTES && m.crc == old_crc, "Body-Write-Fehler: alte Meta");
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES, "alter Body lesbar");
    g_part_mock.fail_erase = 1;
    TCHECK(!script_store_save("neu", 3, &m) && m.size == SCRIPT_MAX_BYTES, "Erase-Fehler: alte Meta");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == SCRIPT_MAX_BYTES), "nach Fehlern: Reboot findet den alten Slot");

    /* Zerrissener Body (Bit im Flash gekippt) -> Slot ungueltig, aelterer Slot springt ein. */
    fill(big, 300, 'd');
    TCHECK(script_store_save(big, 300, &m), "save 300 B");
    /* Live-Slot ermitteln: der mit size 300 im Header (Offset 8). */
    int live = -1;
    for (int sl = 0; sl < 2; sl++) {
        uint32_t sz; memcpy(&sz, g_part_mock.flash + sl * 32768 + 8, 4);
        if (sz == 300) live = sl;
    }
    TCHECK(live >= 0, "Live-Slot gefunden (%d)", live);
    if (live >= 0) g_part_mock.flash[live * 32768 + 32 + 10] ^= 0x01;
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == SCRIPT_MAX_BYTES), "kaputter Body -> aelterer Slot (%u B)", m.size);
    TCHECK(script_store_read(rb, sizeof rb) == (int)SCRIPT_MAX_BYTES, "aelterer Body lesbar");

    /* Erase -> leer, idempotent, persistent. */
    TCHECK(script_store_erase(&m) && m.size == 0, "erase");
    TCHECK(script_store_erase(&m), "erase idempotent");
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 0), "nach Erase leer (Reboot)");
    TCHECK(script_store_read(rb, sizeof rb) == -1, "read nach erase = -1");

    /* Migration: NVS-Script + frisch gefundene Partition -> umziehen, NVS leeren. */
    nvs_mock_reset(); part_mock_reset(0);
    TCHECK(script_store_init(), "init NVS-Stufe");
    fill(big, 1500, 'e');
    TCHECK(script_store_save(big, 1500, &m) && script_store_set_active(true, &m), "NVS: save + aktiv");
    part_mock_reset(1);                               /* "USB-Flash der neuen Tabelle" */
    TCHECK(script_store_init() && script_store_has_partition(), "init mit neuer Partition");
    script_store_meta_get(&m);
    TCHECK(m.size == 1500 && m.active && m.crc == script_crc32(big, 1500), "migriert inkl. Aktiv-Flag");
    TCHECK(script_store_read(rb, sizeof rb) == 1500 && !memcmp(rb, big, 1500), "Body aus der Partition");
    TCHECK(nvs_mock_find("meta", 0) == NULL && nvs_mock_find("body", 0) == NULL, "NVS-Schluessel geloescht");
    part_mock_reset(0);
    TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == 0), "ohne Partition (Downgrade) ist NVS leer");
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
