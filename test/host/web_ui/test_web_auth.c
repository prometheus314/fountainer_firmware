// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test web_auth.c (pure): Base64 decoder (RFC 4648 vectors, strict
 * syntax), Basic auth check (scheme, credentials, empty password =
 * locked, colon in the password), lockout state machine (5 failed attempts
 * -> 60 s lock, expiry, success resets).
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
    TCHECK(web_base64_decode("Zm9", 3, out, sizeof out) == 0, "length not divisible by 4");
    TCHECK(web_base64_decode("Zm9v!A==", 8, out, sizeof out) == 0, "invalid character");
    TCHECK(web_base64_decode("Zg==Zg==", 8, out, sizeof out) == 0, "padding in the middle");
    TCHECK(web_base64_decode("Z===", 4, out, sizeof out) == 0, "three padding characters");
    TCHECK(web_base64_decode("Zm9vYmFy", 8, out, 3) == 0, "destination buffer too small");
    TCHECK(web_base64_decode("", 0, out, sizeof out) == 0, "empty");
}

static void suite_auth(void)
{
    const char *ok = "Basic YWRtaW46Zm91bnRhaW5lcg==";   /* admin:fountainer */
    TCHECK(web_auth_check(ok, "admin", "fountainer"), "correct");
    TCHECK(web_auth_check("basic YWRtaW46Zm91bnRhaW5lcg==", "admin", "fountainer"), "scheme case-insensitive");
    TCHECK(!web_auth_check(ok, "admin", "fountaineR"), "wrong password");
    TCHECK(!web_auth_check(ok, "Admin", "fountainer"), "wrong user");
    TCHECK(!web_auth_check(ok, "admin", ""), "empty password locks");
    TCHECK(!web_auth_check(ok, "admin", NULL), "NULL password locks");
    TCHECK(!web_auth_check(NULL, "admin", "fountainer"), "no header");
    TCHECK(!web_auth_check("Bearer abc", "admin", "fountainer"), "different scheme");
    TCHECK(!web_auth_check("Basic", "admin", "fountainer"), "scheme without token");
    TCHECK(!web_auth_check("Basic ", "admin", "fountainer"), "empty token");
    TCHECK(!web_auth_check("Basic !!!!", "admin", "fountainer"), "token not Base64");
    TCHECK(!web_auth_check("Basic YWRtaW46Zm91bnRhaW5lcg", "admin", "fountainer"), "token without padding");
    /* "admin:a:b" -> password contains a colon */
    TCHECK(web_auth_check("Basic YWRtaW46YTpi", "admin", "a:b"), "colon in the password");
    /* "admin:a" / "b" yields the same string "admin:a:b" - Basic auth cannot
     * tell them apart by design (RFC 7617), no test. */
    /* a prefix/suffix must not be enough */
    TCHECK(!web_auth_check(ok, "admin", "fountaine"), "password prefix");
    TCHECK(!web_auth_check(ok, "admin", "fountainer1"), "password suffix");
}

static void suite_lockout(void)
{
    web_lockout_t l;
    web_lockout_init(&l);
    int64_t t = 1000;
    TCHECK(web_lockout_allowed(&l, t), "initially allowed");
    for (unsigned i = 1; i < WEB_AUTH_MAX_FAILS; i++) {
        TCHECK(!web_lockout_fail(&l, t), "failed attempt %u does not lock yet", i);
        TCHECK(web_lockout_allowed(&l, t), "allowed after %u failed attempts", i);
    }
    TCHECK(web_lockout_fail(&l, t), "5th failed attempt locks");
    TCHECK(!web_lockout_allowed(&l, t), "locked");
    TCHECK(!web_lockout_allowed(&l, t + WEB_AUTH_LOCK_MS - 1), "locked just before expiry");
    TCHECK(web_lockout_allowed(&l, t + WEB_AUTH_LOCK_MS), "allowed after expiry");
    TCHECK(l.total_fails == WEB_AUTH_MAX_FAILS, "total counter %u", (unsigned)l.total_fails);

    /* After expiry a new window counts from the start. */
    t += WEB_AUTH_LOCK_MS;
    TCHECK(!web_lockout_fail(&l, t), "new window: 1st failed attempt does not lock");
    TCHECK(l.lock_until_ms == 0, "expired lock cleared");
    web_lockout_success(&l);
    TCHECK(l.fails == 0 && web_lockout_allowed(&l, t), "success resets the window");
    TCHECK(l.total_fails == WEB_AUTH_MAX_FAILS + 1, "total counter stays");
}

int main(void)
{
    suite_base64();
    suite_auth();
    suite_lockout();
    return tcheck_summary("test_web_auth");
}
