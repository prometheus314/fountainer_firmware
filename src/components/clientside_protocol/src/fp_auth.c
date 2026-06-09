// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "fp_auth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/md.h"

/* fp_auth.c — HMAC-SHA256 message authentication of the Fountain v2.2 protocol.
 *
 * MAC input (13 fields joined with 0x1F): v, type, direction, device_id, serial, ts,
 * msg_id, in_reply_to, kid, seq, server_nonce, client_nonce, body_hash — where
 * body_hash = sha256-hex of the JCS-like canonical JSON of the message WITHOUT the
 * envelope keys. The MAC is the first 16 bytes of the HMAC, base64-encoded.
 * Everything here must stay byte-identical to the server (auth.py) — the golden
 * vector test (test/host/test_auth_golden.c) guards that. Pure cJSON + mbedTLS.
 * Used by fp_session.c (sign_c2s / verify_s2c) for both the cloud and the local
 * maintenance sessions.
 */

/* ----- dynamic string buffer (portable; no open_memstream) -------- */
typedef struct {
    char  *p;          /* malloc'd, NUL-terminated                                   */
    size_t len, cap;
    bool   oom;        /* an append or a helper allocation failed -> text incomplete */
} sb_t;

/* sb_init — allocate an empty 128-byte string buffer. false on OOM.
 *
 * Called by: fp_auth_canon_build, compute_mac
 */
static bool sb_init(sb_t *s) {
    s->cap = 128; s->len = 0; s->oom = false;
    s->p = malloc(s->cap);
    if (!s->p) return false;
    s->p[0] = '\0';
    return true;
}
/* sb_putn — append n bytes, growing the buffer by doubling. false on OOM.
 *
 * On OOM the buffer keeps its old content and s->oom is latched; callers (emit_*,
 * canon_write) ignore the result, the owners of the buffer (fp_auth_canon_build,
 * compute_mac) check the latch and discard the incomplete text.
 * Called by: sb_putc, sb_puts
 */
static bool sb_putn(sb_t *s, const char *d, size_t n) {
    if (s->len + n + 1 > s->cap) {
        size_t nc = s->cap * 2;
        while (nc < s->len + n + 1) nc *= 2;
        char *np = realloc(s->p, nc);
        if (!np) { s->oom = true; return false; }
        s->p = np; s->cap = nc;
    }
    memcpy(s->p + s->len, d, n);
    s->len += n; s->p[s->len] = '\0';
    return true;
}
/* sb_putc / sb_puts — append one char / a NUL-terminated string (see sb_putn). */
static bool sb_putc(sb_t *s, char c) { return sb_putn(s, &c, 1); }
static bool sb_puts(sb_t *s, const char *z) { return sb_putn(s, z, strlen(z)); }

/* ----- mbedTLS helpers --------------------------------------------------- */

/* md_sha256 — one-shot SHA-256 of n bytes into out[32].
 *
 * Returns false when mbedTLS fails (its context is heap-allocated); out is then
 * undefined and must not be used.
 * Called by: fp_auth_sha256_hex
 */
static bool md_sha256(const uint8_t *in, size_t n, uint8_t out[32]) {
    const mbedtls_md_info_t *mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mi && mbedtls_md(mi, in, n, out) == 0;
}
/* md_hmac — one-shot HMAC-SHA256 (key kl bytes) of n bytes into out[32].
 *
 * Returns false when mbedTLS fails (its context is heap-allocated); out is then
 * undefined and must not be used.
 * Called by: compute_mac
 * Related: fp_config_t.auth_key (32 bytes from factory_config hmac_key)
 */
static bool md_hmac(const uint8_t *key, size_t kl,
                    const uint8_t *in, size_t n, uint8_t out[32]) {
    const mbedtls_md_info_t *mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mi && mbedtls_md_hmac(mi, key, kl, in, n, out) == 0;
}

/* fp_auth_base64_encode — standard base64 (with padding) of n bytes, malloc'd.
 *
 * Two-pass mbedtls_base64_encode (size probe, then encode). NULL on OOM or encode
 * error. Caller frees.
 * Called by: compute_mac (MAC text), fp_session_hello_send (client nonce)
 */
char *fp_auth_base64_encode(const uint8_t *data, size_t n) {
    size_t olen = 0;
    mbedtls_base64_encode(NULL, 0, &olen, data, n);   /* required size incl. NUL */
    char *out = malloc(olen ? olen : 1);
    if (!out) return NULL;
    if (mbedtls_base64_encode((unsigned char *)out, olen, &olen, data, n) != 0) {
        free(out); return NULL;
    }
    out[olen] = '\0';
    return out;
}

/* fp_auth_hex_decode — parse a hex string into bytes; -1 on odd length/overflow/
 * non-hex. sscanf("%2x") also tolerates leading whitespace or a sign inside a pair,
 * so the check is lenient rather than strict.
 *
 * Called by: test/host/test_auth_golden.c (key material); not used on the target
 *            (factory_config delivers the key as raw bytes)
 */
int fp_auth_hex_decode(const char *hex, uint8_t *out, size_t outcap) {
    size_t n = strlen(hex);
    if (n % 2 != 0 || n / 2 > outcap) return -1;
    for (size_t i = 0; i < n; i += 2) {
        unsigned v;
        if (sscanf(hex + i, "%2x", &v) != 1) return -1;
        out[i / 2] = (uint8_t)v;
    }
    return (int)(n / 2);
}

/* fp_auth_sha256_hex — SHA-256 of a byte string as 64 lowercase hex chars + NUL.
 *
 * If the digest cannot be computed (mbedTLS out of memory) out becomes the empty
 * string, which no caller accepts as a hash.
 * Called by: fp_auth_body_hash_build
 * Calls: md_sha256
 */
void fp_auth_sha256_hex(const char *data, size_t len, char out[65]) {
    uint8_t d[32];
    if (!md_sha256((const uint8_t *)data, len, d)) { out[0] = '\0'; return; }
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", d[i]);
    out[64] = '\0';
}

/* ----- canonical serialization (JCS-like) ------------------------------ */

/* emit_string — write a JSON string literal with JCS escaping.
 *
 * Escapes " \ and the C0 controls (\b \f \n \r \t, others as \u00XX); all other
 * bytes — including UTF-8 multibyte sequences — are copied verbatim, matching
 * Python's json.dumps(ensure_ascii=False) on the server.
 * Called by: canon_write (keys and string values)
 */
static void emit_string(sb_t *s, const char *z) {
    sb_putc(s, '"');
    for (const unsigned char *p = (const unsigned char *)z; *p; p++) {
        switch (*p) {
            case '"':  sb_puts(s, "\\\""); break;
            case '\\': sb_puts(s, "\\\\"); break;
            case '\b': sb_puts(s, "\\b");  break;
            case '\f': sb_puts(s, "\\f");  break;
            case '\n': sb_puts(s, "\\n");  break;
            case '\r': sb_puts(s, "\\r");  break;
            case '\t': sb_puts(s, "\\t");  break;
            default:
                if (*p < 0x20) { char b[8]; sprintf(b, "\\u%04x", *p); sb_puts(s, b); }
                else sb_putc(s, (char)*p);
        }
    }
    sb_putc(s, '"');
}

/* emit_number — write a JSON number in the shortest round-trip form (JCS).
 *
 * Integral values within +-9e15 print as plain integers ("%lld"); everything
 * else probes 15..17 significant digits and takes the first that round-trips
 * through strtod (see the inline rationale — fixed %.17g broke float dp_writes).
 * NaN/Inf are not expected on the wire (cJSON would print null).
 * Called by: canon_write
 */
static void emit_number(sb_t *s, const cJSON *n) {
    char b[32];
    double d = n->valuedouble;
    /* Range test FIRST: converting a double outside the long long range (1e300,
     * inf) is undefined behaviour, so the cast may only run for small values. */
    if (d >= -9.0e15 && d <= 9.0e15 && d == (double)(long long)d) {
        snprintf(b, sizeof b, "%lld", (long long)d);     /* integer short (JCS) */
    } else {
        /* JCS (RFC 8785) requires the SHORTEST round-trip representation —
         * this is what Python's json.dumps emits on the server side. A
         * fixed %.17g would print 34.47 as "34.469999999999999" and the
         * MACs would diverge (observed live as auth_failed on float
         * dp_writes). Probe 15..17 significant digits, take the first
         * that round-trips. */
        for (int prec = 15; prec <= 17; prec++) {
            snprintf(b, sizeof b, "%.*g", prec, d);
            if (strtod(b, NULL) == d) break;
        }
    }
    sb_puts(s, b);
}

/* cmp_name — qsort comparator: object keys in byte-wise (strcmp) order.
 *
 * Byte order equals code-point order for UTF-8, which is what JCS/Python
 * sort_keys produce for the ASCII keys used by the protocol.
 * Called by: canon_write (qsort)
 */
static int cmp_name(const void *a, const void *b) {
    return strcmp((*(const cJSON *const *)a)->string,
                  (*(const cJSON *const *)b)->string);
}

/* canon_write — recursive canonical serializer (objects sorted, no whitespace).
 *
 * Objects: children collected into a temporary array, sorted by cmp_name, emitted
 * as "key":value pairs. Arrays keep their order. Strings/numbers go through emit_*;
 * true/false/null as literals. Allocates one pointer array per object level; if
 * that calloc fails the object is skipped and s->oom is latched (the caller then
 * discards the text).
 * Called by: fp_auth_canon_build (and itself)
 */
static void canon_write(sb_t *s, const cJSON *n) {
    if (cJSON_IsObject(n)) {
        int cnt = cJSON_GetArraySize(n);
        const cJSON **kids = calloc(cnt > 0 ? cnt : 1, sizeof(*kids));
        if (!kids) { s->oom = true; return; }
        int i = 0;
        for (const cJSON *c = n->child; c; c = c->next) kids[i++] = c;
        qsort(kids, cnt, sizeof(*kids), cmp_name);
        sb_putc(s, '{');
        for (i = 0; i < cnt; i++) {
            if (i) sb_putc(s, ',');
            emit_string(s, kids[i]->string);
            sb_putc(s, ':');
            canon_write(s, kids[i]);
        }
        sb_putc(s, '}');
        free(kids);
    } else if (cJSON_IsArray(n)) {
        sb_putc(s, '[');
        int i = 0;
        for (const cJSON *c = n->child; c; c = c->next, i++) {
            if (i) sb_putc(s, ',');
            canon_write(s, c);
        }
        sb_putc(s, ']');
    } else if (cJSON_IsString(n)) {
        emit_string(s, n->valuestring);
    } else if (cJSON_IsNumber(n)) {
        emit_number(s, n);
    } else if (cJSON_IsTrue(n)) {
        sb_puts(s, "true");
    } else if (cJSON_IsFalse(n)) {
        sb_puts(s, "false");
    } else {
        sb_puts(s, "null");
    }
}

/* fp_auth_canon_build — canonical JSON text of a cJSON tree (malloc'd, caller frees).
 *
 * NULL on OOM (initial buffer, growth, or the per-object sort array) — never a
 * truncated text. This is the input of the body hash.
 * Called by: fp_auth_body_hash_build, test/host/test_auth_golden.c
 * Calls: sb_init, canon_write
 */
char *fp_auth_canon_build(const cJSON *node) {
    sb_t s;
    if (!sb_init(&s)) return NULL;
    canon_write(&s, node);
    if (s.oom) { free(s.p); return NULL; }
    return s.p;
}

/* Envelope keys excluded from the body hash (must match fp_envelope_build + server). */
static const char *ENVELOPE[] = {"v", "type", "serial", "ts",
                                 "msg_id", "in_reply_to", "auth"};

/* fp_auth_body_hash_build — sha256-hex of the canonical message body.
 *
 * Deep-copies msg, strips the ENVELOPE keys (including any existing "auth"),
 * canonicalizes and hashes. The envelope fields are covered separately as plain
 * MAC input fields (compute_mac). The keys are removed by EXACT name, like the
 * server does: a body field such as "Serial" or "Auth" is NOT an envelope key and
 * stays covered by the hash. On failure (msg NULL, out of memory in the copy, the
 * canonical text or the digest) out becomes the empty string; mac_of_msg treats
 * that as "no MAC".
 * Called by: fp_auth_message_sign, fp_auth_message_verify, test_auth_golden.c
 * Calls: cJSON_Duplicate, fp_auth_canon_build, fp_auth_sha256_hex
 */
void fp_auth_body_hash_build(const cJSON *msg, char out[65]) {
    out[0] = '\0';
    cJSON *body = cJSON_Duplicate(msg, 1);
    if (!body) return;
    for (size_t i = 0; i < sizeof(ENVELOPE) / sizeof(ENVELOPE[0]); i++)
        cJSON_DeleteItemFromObjectCaseSensitive(body, ENVELOPE[i]);
    char *canon = fp_auth_canon_build(body);
    cJSON_Delete(body);
    if (!canon) return;
    fp_auth_sha256_hex(canon, strlen(canon), out);
    free(canon);
}

/* ----- MAC input + Sign/Verify ---------------------------------------- */

/* field_str — envelope field as a malloc'd string for the MAC input.
 *
 * Missing field or non-string/non-number -> "" (empty, NOT absent — the server
 * does the same). Numbers are rendered as integers ("%lld"), which is what v and ts
 * are. Caller frees. NULL only on OOM (mac_of_msg then gives up).
 * Called by: fp_auth_message_sign, fp_auth_message_verify
 */
static char *field_str(const cJSON *msg, const char *key) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(msg, key);
    if (!it) return strdup("");
    if (cJSON_IsString(it)) return strdup(it->valuestring);
    if (cJSON_IsNumber(it)) {
        char b[32];
        snprintf(b, sizeof b, "%lld", (long long)it->valuedouble);
        return strdup(b);
    }
    return strdup("");
}

/* compute_mac — HMAC over the 13 MAC fields, truncated to 128 bits, base64.
 *
 * Joins the fields with the 0x1F unit separator (NULL -> ""), HMAC-SHA256 with the
 * session key, keeps the first 16 bytes and base64-encodes them (malloc'd; NULL on
 * OOM or HMAC failure — never a MAC over an incomplete input or from an unset
 * digest buffer). direction is "c2s" or "s2c"; the nonces bind the MAC to this
 * connection.
 * Called by: fp_auth_message_sign, fp_auth_message_verify
 * Calls: sb_*, md_hmac, fp_auth_base64_encode
 */
static char *compute_mac(const uint8_t *key, size_t keylen,
                         const char *v, const char *type, const char *direction,
                         const char *device_id, const char *serial, const char *ts,
                         const char *msg_id, const char *in_reply_to,
                         const char *kid, const char *seq,
                         const char *server_nonce, const char *client_nonce,
                         const char *body_hash) {
    const char *fields[13] = {v, type, direction, device_id, serial, ts, msg_id,
                              in_reply_to, kid, seq, server_nonce, client_nonce,
                              body_hash};
    sb_t s;
    if (!sb_init(&s)) return NULL;
    for (int i = 0; i < 13; i++) {
        if (i) sb_putc(&s, (char)0x1F);
        sb_puts(&s, fields[i] ? fields[i] : "");
    }
    uint8_t mac[32];
    bool ok = !s.oom && md_hmac(key, keylen, (const uint8_t *)s.p, s.len, mac);
    free(s.p);
    if (!ok) return NULL;
    return fp_auth_base64_encode(mac, 16);   /* first 128 bits */
}

/* mac_of_msg — MAC of an envelope: extract the six header fields, hash the
 * body and run compute_mac. The sign and verify paths share this so the field
 * list can never drift between them. Returns the malloc'd base64 MAC; NULL when
 * the body hash or one of the field copies could not be produced (OOM).
 * Called by: fp_auth_message_sign, fp_auth_message_verify
 * Calls: fp_auth_body_hash_build, field_str, compute_mac
 */
static char *mac_of_msg(const cJSON *msg, const uint8_t *key, size_t keylen,
                        const char *kid, const char *seqs, const char *direction,
                        const char *device_id, const char *server_nonce,
                        const char *client_nonce) {
    char bhash[65];
    fp_auth_body_hash_build(msg, bhash);
    if (bhash[0] == '\0') return NULL;
    char *vs = field_str(msg, "v"), *type = field_str(msg, "type");
    char *serial = field_str(msg, "serial"), *ts = field_str(msg, "ts");
    char *msg_id = field_str(msg, "msg_id"), *irt = field_str(msg, "in_reply_to");
    char *mac = NULL;
    if (vs && type && serial && ts && msg_id && irt)
        mac = compute_mac(key, keylen, vs, type, direction, device_id, serial,
                          ts, msg_id, irt, kid, seqs, server_nonce,
                          client_nonce ? client_nonce : "", bhash);
    free(vs); free(type); free(serial); free(ts); free(msg_id); free(irt);
    return mac;
}

/* fp_auth_message_sign — compute the MAC of msg and attach msg["auth"].
 *
 * Hashes the body (any previous "auth" is excluded and then replaced), extracts the
 * envelope fields, computes the MAC and adds {kid, seq, mac}. seq is the caller's
 * per-session c2s counter. Returns false when the MAC or the auth object could
 * not be built (OOM); msg then carries no complete "auth" and must not be sent.
 * Called by: sign_c2s (fp_session.c) for ota_check; test_auth_golden.c
 * Calls: mac_of_msg
 * Related: fp_auth_message_verify (mirror image for s2c)
 */
bool fp_auth_message_sign(cJSON *msg, const uint8_t *key, size_t keylen,
                          const char *kid, long seq, const char *direction,
                          const char *device_id, const char *server_nonce,
                          const char *client_nonce) {
    char seqs[24];
    snprintf(seqs, sizeof seqs, "%ld", seq);
    char *mac = mac_of_msg(msg, key, keylen, kid, seqs, direction, device_id,
                           server_nonce, client_nonce);
    if (!mac) return false;
    cJSON *a = cJSON_CreateObject();
    bool ok = a && cJSON_AddStringToObject(a, "kid", kid) &&
              cJSON_AddNumberToObject(a, "seq", (double)seq) &&
              cJSON_AddStringToObject(a, "mac", mac);
    free(mac);
    if (ok) {
        cJSON_DeleteItemFromObjectCaseSensitive(msg, "auth");
        ok = cJSON_AddItemToObject(msg, "auth", a);
    }
    if (!ok) cJSON_Delete(a);
    return ok;
}

/* fp_auth_message_verify — check msg["auth"] against the recomputed MAC.
 *
 * Validates the shape (auth object, kid string == expected_kid, numeric seq, mac
 * string), recomputes the MAC with the message's own seq and compares the base64
 * strings. Returns 1 on match, 0 otherwise with *reason set to one of missing_auth /
 * kid_mismatch / bad_seq / bad_mac / mac_mismatch. Does NOT check replay — that is
 * fp_replay_check in the caller. The comparison is a plain strcmp (not constant-time);
 * acceptable here because the MAC is 128 bit and the channel is TLS.
 * Called by: verify_s2c (fp_session.c), test_auth_golden.c
 * Calls: mac_of_msg
 */
int fp_auth_message_verify(const cJSON *msg, const uint8_t *key, size_t keylen,
                           const char *expected_kid, const char *direction,
                           const char *device_id, const char *server_nonce,
                           const char *client_nonce, const char **reason) {
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(msg, "auth");
    if (!cJSON_IsObject(a)) { *reason = "missing_auth"; return 0; }
    const cJSON *kid = cJSON_GetObjectItemCaseSensitive(a, "kid");
    const cJSON *seq = cJSON_GetObjectItemCaseSensitive(a, "seq");
    const cJSON *mac = cJSON_GetObjectItemCaseSensitive(a, "mac");
    if (!cJSON_IsString(kid) || strcmp(kid->valuestring, expected_kid) != 0) {
        *reason = "kid_mismatch"; return 0;
    }
    if (!cJSON_IsNumber(seq)) { *reason = "bad_seq"; return 0; }
    if (!cJSON_IsString(mac)) { *reason = "bad_mac"; return 0; }

    char seqs[24];
    snprintf(seqs, sizeof seqs, "%lld", (long long)seq->valuedouble);
    char *want = mac_of_msg(msg, key, keylen, kid->valuestring, seqs, direction,
                            device_id, server_nonce, client_nonce);
    int ok = (want && strcmp(want, mac->valuestring) == 0);
    if (!ok) *reason = "mac_mismatch";
    free(want);
    return ok;
}

/* fp_replay_check — accept seq only if strictly greater than the last accepted.
 *
 * Adopts seq on success. Gaps are allowed (the server may skip numbers); equal or
 * lower values are replays/reorders and are rejected. Reset per connection via
 * fp_replay_reset (fp_session_reset/close).
 * Called by: verify_s2c (fp_session.c)
 */
bool fp_replay_check(fp_replay_t *r, long seq) {
    if (seq <= r->last) return false;
    r->last = seq;
    return true;
}
