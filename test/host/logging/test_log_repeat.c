// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test log_repeat.c (pur): erste Meldung passiert, Wiederholungen im
 * 60-s-Fenster werden unterdrueckt, Fensterablauf liefert genau EINE
 * Zusammenfassung mit Zaehler, Wechsel des Schluessels (Text, Args, Level,
 * Modul, Event) wird erkannt, alternierende Fluten (A,B,C) werden mit 4
 * Slots unterdrueckt, LRU-Verdraengung flusht die Zusammenfassung,
 * Zeitreihen-Events sind ausgenommen, periodischer Flush.
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "log_repeat.h"
#include "logging.h"

static log_repeat_t r;
static log_repeat_summary_t sum;

static int chk(uint32_t t, uint8_t lvl, uint8_t mod, uint16_t ev, const char *txt)
{
    return log_repeat_check(&r, t, lvl, mod, ev, NULL, 0, txt, &sum);
}

static void suite_basic(void)
{
    log_repeat_init(&r);
    TCHECK(chk(1000, 2, 7, 1, "ADS1115 read error"), "erste Meldung passiert");
    TCHECK(!sum.pending, "keine Zusammenfassung");
    for (int i = 0; i < 299; i++)
        TCHECK(!chk(1200 + i * 200, 2, 7, 1, "ADS1115 read error") || 0, "Wiederholung %d unterdrueckt", i);
    TCHECK(!sum.pending, "waehrend des Fensters keine Zusammenfassung");
    /* Fenster (60 s ab erster Meldung) abgelaufen -> passiert + Summary(299) */
    TCHECK(chk(1000 + 60000, 2, 7, 1, "ADS1115 read error"), "nach Fenster passiert wieder");
    TCHECK(sum.pending && sum.count == 299, "Zusammenfassung 299 (ist %u)", (unsigned)sum.count);
    TCHECK(sum.span_ms == 1200 + 298 * 200 - 1000, "Spanne %u ms", (unsigned)sum.span_ms);
    TCHECK(!strncmp(sum.text, "ADS1115 read error", 18), "Text in Zusammenfassung");
    TCHECK(sum.level == 2 && sum.module == 7 && sum.event == 1, "Schluessel in Zusammenfassung");
    /* Naechste Wiederholung: neues Fenster, Zaehler frisch */
    TCHECK(!chk(61500, 2, 7, 1, "ADS1115 read error") && !sum.pending, "neues Fenster unterdrueckt still");
}

static void suite_keys(void)
{
    log_repeat_init(&r);
    chk(0, 2, 7, 1, "x");
    TCHECK(chk(10, 3, 7, 1, "x"), "anderes Level = anderer Schluessel");
    TCHECK(chk(20, 2, 8, 1, "x"), "anderes Modul");
    TCHECK(chk(30, 2, 7, 2, "x"), "anderes Event");
    TCHECK(!chk(40, 2, 7, 1, "x"), "gleicher Schluessel weiterhin unterdrueckt");
    int32_t a1[2] = { 1, 2 }, a2[2] = { 1, 3 };
    log_repeat_init(&r);
    TCHECK(log_repeat_check(&r, 0, 2, 7, 1, a1, 2, "y", &sum), "mit Args erste");
    TCHECK(!log_repeat_check(&r, 1, 2, 7, 1, a1, 2, "y", &sum), "gleiche Args unterdrueckt");
    TCHECK(log_repeat_check(&r, 2, 2, 7, 1, a2, 2, "y", &sum), "andere Args passieren");
    TCHECK(log_repeat_check(&r, 3, 2, 7, 1, a1, 1, "y", &sum), "andere Argzahl passiert");
}

static void suite_alternating_and_lru(void)
{
    log_repeat_init(&r);
    const char *t[3] = { "A", "B", "C" };
    int passed = 0;
    for (int i = 0; i < 300; i++) passed += chk(i * 66, 2, 7, 1, t[i % 3]) ? 1 : 0;
    TCHECK(passed == 3, "A,B,C-Flut: nur 3 von 300 passieren (%d)", passed);
    /* 4. und 5. Schluessel: D belegt den freien Slot, E verdraengt den LRU (A) */
    TCHECK(chk(20000, 2, 7, 1, "D") && !sum.pending, "D nimmt freien Slot");
    TCHECK(chk(20001, 2, 7, 1, "E"), "E passiert");
    TCHECK(sum.pending && sum.text[0] == 'A' && sum.count == 99, "LRU A verdraengt -> Zusammenfassung 99 (%u)", (unsigned)sum.count);
    TCHECK(chk(20002, 2, 7, 1, "A"), "A nach Verdraengung wieder erste Meldung");
    TCHECK(sum.pending && sum.text[0] == 'B', "B als LRU verdraengt");
}

static void suite_exempt_and_flush(void)
{
    log_repeat_init(&r);
    int32_t a[2] = { 5, 5 };
    for (int i = 0; i < 10; i++)
        TCHECK(log_repeat_check(&r, i, 4, 3, LOG_EVT_PM_SAMPLE, a, 2, "sample", &sum), "PM_SAMPLE %d nie unterdrueckt", i);
    TCHECK(log_repeat_check(&r, 0, 3, 2, LOG_EVT_NET_SAMPLE, a, 2, NULL, &sum) &&
           log_repeat_check(&r, 1, 3, 2, LOG_EVT_NET_SAMPLE, a, 2, NULL, &sum), "NET_SAMPLE ausgenommen");
    TCHECK(log_repeat_exempt(LOG_EVT_PM_EVENT) && !log_repeat_exempt(LOG_EVT_TEXT), "Ausnahmeliste");

    log_repeat_init(&r);
    chk(0, 2, 7, 1, "F");
    for (int i = 1; i <= 5; i++) chk(i, 2, 7, 1, "F");
    TCHECK(!log_repeat_flush_expired(&r, 59999, &sum), "vor Ablauf nichts zu flushen");
    TCHECK(log_repeat_flush_expired(&r, 60000, &sum) && sum.count == 5 && sum.text[0] == 'F', "Flush liefert Zusammenfassung 5");
    TCHECK(!log_repeat_flush_expired(&r, 60000, &sum), "zweiter Flush leer");
    TCHECK(!chk(60001, 2, 7, 1, "F") && !sum.pending, "nach Flush: Slot lebt, Wiederholung still unterdrueckt");

    /* Pre-Reboot: flush_all schliesst offene Laeufe OHNE Fensterbedingung */
    log_repeat_init(&r);
    chk(0, 2, 7, 1, "A"); for (int i = 1; i <= 3; i++) chk(i, 2, 7, 1, "A");
    chk(0, 3, 7, 1, "B"); for (int i = 1; i <= 7; i++) chk(i, 3, 7, 1, "B");
    chk(0, 2, 7, 2, "C");                              /* kein Lauf: nichts zu flushen */
    TCHECK(!log_repeat_flush_expired(&r, 100, &sum), "expired: innerhalb des Fensters nichts");
    TCHECK(log_repeat_flush_all(&r, 100, &sum) && sum.count == 3 && sum.text[0] == 'A', "flush_all: Lauf A (3)");
    TCHECK(log_repeat_flush_all(&r, 100, &sum) && sum.count == 7 && sum.text[0] == 'B', "flush_all: Lauf B (7)");
    TCHECK(!log_repeat_flush_all(&r, 100, &sum) && !sum.pending, "flush_all: danach leer (C ohne Lauf)");
    TCHECK(!chk(101, 2, 7, 1, "A") && !sum.pending, "nach flush_all: Wiederholung wieder still gezaehlt");
}

int main(void)
{
    suite_basic();
    suite_keys();
    suite_alternating_and_lru();
    suite_exempt_and_flush();
    return tcheck_summary("test_log_repeat");
}
