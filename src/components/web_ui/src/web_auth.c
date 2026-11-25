// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * web_auth — see web_auth.h.
 */
#include "web_auth.h"
#include "script_chunks.h"

#include <string.h>

/* web_base64_decode — strict decoder, shared with the script transfer
 * (script_chunks.c holds the implementation; one Base64 in the firmware).
 * Called by: web_auth_check, host tests, selftest
 * Calls: script_b64_decode
 */
size_t web_base64_decode(const char *in, size_t in_len, uint8_t *out, size_t cap)
{
    return script_b64_decode(in, in_len, out, cap);
}

/* ct_equal — constant-time comparison of two buffers of possibly different
 * length; the length difference leaks only as "not equal".
 * Called by: web_auth_check
 */
static bool ct_equal(const uint8_t *a, size_t la, const uint8_t *b, size_t lb)
{
    uint8_t diff = (uint8_t)(la != lb);
    size_t n = la < lb ? la : lb;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    /* Walk the longer tail too, so timing does not depend on where they differ. */
    for (size_t i = n; i < la; i++) diff |= a[i];
    for (size_t i = n; i < lb; i++) diff |= b[i];
    return diff == 0;
}

/* web_auth_check — parse "Basic <b64>" and compare with "user:pass".
 *
 * Scheme match is case-insensitive ("basic" is legal per RFC 7235); exactly
 * one space separates scheme and token. Credential strings longer than 190
 * bytes are rejected (Web_User/Web_Password are 63 chars max anyway).
 * Called by: web_server auth gate, host tests, selftest
 * Calls: web_base64_decode, ct_equal
 */
bool web_auth_check(const char *auth_header, const char *user, const char *pass)
{
    if (!auth_header || !user || !pass || pass[0] == '\0') return false;
    if (strncasecmp(auth_header, "Basic ", 6) != 0) return false;
    const char *tok = auth_header + 6;
    size_t tok_len = strlen(tok);
    if (tok_len == 0 || tok_len > 256) return false;

    uint8_t decoded[192];
    size_t n = web_base64_decode(tok, tok_len, decoded, sizeof decoded);
    if (n == 0) return false;

    char expect[192];
    size_t lu = strlen(user), lp = strlen(pass);
    if (lu + 1 + lp >= sizeof expect) return false;
    memcpy(expect, user, lu);
    expect[lu] = ':';
    memcpy(expect + lu + 1, pass, lp);
    return ct_equal(decoded, n, (const uint8_t *)expect, lu + 1 + lp);
}

/* web_lockout_init — reset the lockout state (no failures, not locked).
 *
 * Called by: server_start (web_server.c)
 */
void web_lockout_init(web_lockout_t *l) { memset(l, 0, sizeof *l); }

/* web_lockout_allowed — not locked, or the lock has expired.
 * Called by: web_server auth gate
 */
bool web_lockout_allowed(const web_lockout_t *l, int64_t now_ms)
{
    return l->lock_until_ms == 0 || now_ms >= l->lock_until_ms;
}

/* web_lockout_fail — count a failure; the MAX_FAILS-th consecutive one locks
 * for LOCK_MS and resets the consecutive counter (a new window starts after
 * the lock). An expired lock is cleared first.
 * Called by: web_server auth gate
 */
bool web_lockout_fail(web_lockout_t *l, int64_t now_ms)
{
    if (l->lock_until_ms && now_ms >= l->lock_until_ms) l->lock_until_ms = 0;
    l->total_fails++;
    if (++l->fails >= WEB_AUTH_MAX_FAILS) {
        l->fails = 0;
        l->lock_until_ms = now_ms + (int64_t)WEB_AUTH_LOCK_MS;
        return true;
    }
    return false;
}

/* web_lockout_success — a valid login clears the consecutive-failure count and any lock.
 *
 * total_fails keeps counting (diagnostics).
 * Called by: web_server auth gate
 */
void web_lockout_success(web_lockout_t *l) { l->fails = 0; l->lock_until_ms = 0; }
