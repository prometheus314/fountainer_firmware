// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test web_auth.c (pur): Base64-Decoder (RFC-4648-Vektoren, strikte
 * Syntax), Basic-Auth-Pruefung (Schema, Zugangsdaten, leeres Passwort =
 * gesperrt, Doppelpunkt im Passwort), Lockout-Automat (5 Fehlversuche ->
 * 60 s Sperre, Ablauf, Erfolg setzt zurueck).
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "web_auth.h"

static int b64_eq(const char *in, const char *expect)
{
    uint8_t out[64];
    size_t n = web_base64_decode(in, strlen(in), out, sizeof out);
    return n == strlen(expect) && memcmp(out, expect, n) == 0;
}

static void suite_base64(void)
{
    TCHECK(b64_eq("Zg==", "f"), "RFC: f");
    TCHECK(b64_eq("Zm8=", "fo"), "RFC: fo");
    TCHECK(b64_eq("Zm9v", "foo"), "RFC: foo");
    TCHECK(b64_eq("Zm9vYg==", "foob"), "RFC: foob");
    TCHECK(b64_eq("Zm9vYmE=", "fooba"), "RFC: fooba");
    TCHECK(b64_eq("Zm9vYmFy", "foobar"), "RFC: foobar");
    TCHECK(b64_eq("YWRtaW46Zm91bnRhaW5lcg==", "admin:fountainer"), "admin:fountainer");
    uint8_t out[8];
    TCHECK(web_base64_decode("Zm9", 3, out, sizeof out) == 0, "Laenge nicht durch 4 teilbar");
    TCHECK(web_base64_decode("Zm9v!A==", 8, out, sizeof out) == 0, "ungueltiges Zeichen");
    TCHECK(web_base64_decode("Zg==Zg==", 8, out, sizeof out) == 0, "Padding mitten drin");
    TCHECK(web_base64_decode("Z===", 4, out, sizeof out) == 0, "drei Padding-Zeichen");
    TCHECK(web_base64_decode("Zm9vYmFy", 8, out, 3) == 0, "Zielpuffer zu klein");
    TCHECK(web_base64_decode("", 0, out, sizeof out) == 0, "leer");
}

static void suite_auth(void)
{
    const char *ok = "Basic YWRtaW46Zm91bnRhaW5lcg==";   /* admin:fountainer */
    TCHECK(web_auth_check(ok, "admin", "fountainer"), "korrekt");
    TCHECK(web_auth_check("basic YWRtaW46Zm91bnRhaW5lcg==", "admin", "fountainer"), "Schema case-insensitiv");
    TCHECK(!web_auth_check(ok, "admin", "fountaineR"), "falsches Passwort");
    TCHECK(!web_auth_check(ok, "Admin", "fountainer"), "falscher Benutzer");
    TCHECK(!web_auth_check(ok, "admin", ""), "leeres Passwort sperrt");
    TCHECK(!web_auth_check(ok, "admin", NULL), "NULL-Passwort sperrt");
    TCHECK(!web_auth_check(NULL, "admin", "fountainer"), "kein Header");
    TCHECK(!web_auth_check("Bearer abc", "admin", "fountainer"), "anderes Schema");
    TCHECK(!web_auth_check("Basic", "admin", "fountainer"), "Schema ohne Token");
    TCHECK(!web_auth_check("Basic ", "admin", "fountainer"), "leeres Token");
    TCHECK(!web_auth_check("Basic !!!!", "admin", "fountainer"), "Token kein Base64");
    TCHECK(!web_auth_check("Basic YWRtaW46Zm91bnRhaW5lcg", "admin", "fountainer"), "Token ohne Padding");
    /* "admin:a:b" -> Passwort enthaelt Doppelpunkt */
    TCHECK(web_auth_check("Basic YWRtaW46YTpi", "admin", "a:b"), "Doppelpunkt im Passwort");
    /* "admin:a" / "b" ergibt dieselbe Zeichenkette "admin:a:b" — Basic-Auth
     * kann das prinzipbedingt nicht unterscheiden (RFC 7617), kein Test. */
    /* Prefix/Suffix duerfen nicht genuegen */
    TCHECK(!web_auth_check(ok, "admin", "fountaine"), "Passwort-Praefix");
    TCHECK(!web_auth_check(ok, "admin", "fountainer1"), "Passwort-Suffix");
}

static void suite_lockout(void)
{
    web_lockout_t l;
    web_lockout_init(&l);
    int64_t t = 1000;
    TCHECK(web_lockout_allowed(&l, t), "initial erlaubt");
    for (unsigned i = 1; i < WEB_AUTH_MAX_FAILS; i++) {
        TCHECK(!web_lockout_fail(&l, t), "Fehlversuch %u sperrt noch nicht", i);
        TCHECK(web_lockout_allowed(&l, t), "nach %u Fehlversuchen erlaubt", i);
    }
    TCHECK(web_lockout_fail(&l, t), "5. Fehlversuch sperrt");
    TCHECK(!web_lockout_allowed(&l, t), "gesperrt");
    TCHECK(!web_lockout_allowed(&l, t + WEB_AUTH_LOCK_MS - 1), "kurz vor Ablauf gesperrt");
    TCHECK(web_lockout_allowed(&l, t + WEB_AUTH_LOCK_MS), "nach Ablauf erlaubt");
    TCHECK(l.total_fails == WEB_AUTH_MAX_FAILS, "Gesamtzaehler %u", (unsigned)l.total_fails);

    /* Nach Ablauf zaehlt ein neues Fenster von vorn. */
    t += WEB_AUTH_LOCK_MS;
    TCHECK(!web_lockout_fail(&l, t), "neues Fenster: 1. Fehlversuch sperrt nicht");
    TCHECK(l.lock_until_ms == 0, "abgelaufene Sperre geloescht");
    web_lockout_success(&l);
    TCHECK(l.fails == 0 && web_lockout_allowed(&l, t), "Erfolg setzt Fenster zurueck");
    TCHECK(l.total_fails == WEB_AUTH_MAX_FAILS + 1, "Gesamtzaehler bleibt");
}

int main(void)
{
    suite_base64();
    suite_auth();
    suite_lockout();
    return tcheck_summary("test_web_auth");
}
