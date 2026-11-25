// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * web_auth — HTTP Basic-Auth check + brute-force lockout (DOKU/WebUI.md).
 * Pure C, no IDF dependency: the server passes the raw Authorization header
 * and the configured credentials, the lockout gets the current time injected.
 * Host-tested in test/host/web_ui/test_web_auth.c, on target in the selftest.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WEB_AUTH_MAX_FAILS   5u        /* consecutive failures ... */
#define WEB_AUTH_LOCK_MS     60000u    /* ... lock the login for this long */
#define WEB_AUTH_DEFAULT_USER "admin"  /* used when Web_User is empty */

typedef struct {
    uint8_t  fails;            /* consecutive failures in the current window */
    int64_t  lock_until_ms;    /* 0 = not locked */
    uint32_t total_fails;      /* since boot (mirrored into Web_Auth_Failures) */
} web_lockout_t;

/* Standard Base64 (RFC 4648, '=' padding, no line breaks). Returns the number
 * of decoded bytes, 0 on any syntax error or when `cap` is too small. */
size_t web_base64_decode(const char *in, size_t in_len, uint8_t *out, size_t cap);

/* true when `auth_header` is "Basic <base64(user:pass)>" matching exactly.
 * An empty or NULL `pass` never matches (login disabled). Comparison is
 * constant-time over the full credential string. */
bool web_auth_check(const char *auth_header, const char *user, const char *pass);

void web_lockout_init(web_lockout_t *l);
/* true when a login attempt may be evaluated now (not locked). */
bool web_lockout_allowed(const web_lockout_t *l, int64_t now_ms);
/* Record a failed attempt; returns true when this one triggered the lock. */
bool web_lockout_fail(web_lockout_t *l, int64_t now_ms);
/* Record a successful login: clears the consecutive counter. */
void web_lockout_success(web_lockout_t *l);
