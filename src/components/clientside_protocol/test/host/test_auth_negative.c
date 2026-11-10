// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host unit test of fp_auth beyond the golden vector: canonicalisation edge
 * cases, hashing/encoding helpers, every reject path of the verifier (tampered
 * envelope/body, wrong key or context, malformed auth block) and the replay
 * counter. Build: run_host_tests.sh. */
#include "fp_auth.h"

#include <limits.h>

#include "test_common.h"

#define EXP_BH  "df69a908821ed289cbaf08d81b4ae7369a6099afb684e1925890053cd255e9e2"
#define EXP_MAC "QsNu1LP0C0yOt5Gvftvbzg=="

/* canon_is — canonical text of a JSON source equals the expected string. */
static bool canon_is(const char *json, const char *expect) {
    cJSON *n = cJSON_Parse(json);
    char *c = fp_auth_canon_build(n);
    bool ok = n && c && strcmp(c, expect) == 0;
    if (!ok) printf("    canon(%s) = %s, expected %s\n", json, c ? c : "(null)", expect);
    free(c);
    cJSON_Delete(n);
    return ok;
}

/* canon_num_is — canonical text of a single number. */
static bool canon_num_is(double d, const char *expect) {
    cJSON *n = cJSON_CreateNumber(d);
    char *c = fp_auth_canon_build(n);
    bool ok = c && strcmp(c, expect) == 0;
    if (!ok) printf("    canon(%.17g) = %s, expected %s\n", d, c ? c : "(null)", expect);
    free(c);
    cJSON_Delete(n);
    return ok;
}

/* hash_of — body hash of a JSON text into out[65]. */
static void hash_of(const char *json, char out[65]) {
    cJSON *n = cJSON_Parse(json);
    fp_auth_body_hash_build(n, out);
    cJSON_Delete(n);
}

/* same_hash — two JSON texts have the same (non-empty) body hash. */
static bool same_hash(const char *a, const char *b) {
    char ha[65], hb[65];
    hash_of(a, ha);
    hash_of(b, hb);
    return ha[0] && strcmp(ha, hb) == 0;
}

/* golden_msg — the signed s2c command of AUTH-CONTRACT.md (seq 1). */
static cJSON *golden_msg(void) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "v", 2);
    cJSON_AddStringToObject(m, "type", "command");
    cJSON_AddNumberToObject(m, "ts", 1718370040000.0);
    cJSON_AddStringToObject(m, "msg_id", "cmd-7");
    cJSON_AddStringToObject(m, "command", "set_state");
    cJSON_AddStringToObject(m, "target_state", "On");
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID, T_SNONCE,
                         T_CNONCE);
    return m;
}

/* verify_std — verify with the golden key/context; *reason gets the reject code. */
static int verify_std(const cJSON *m, const char **reason) {
    *reason = "-";
    return fp_auth_message_verify(m, T_KEY, sizeof T_KEY, "1", "s2c", T_DID,
                                  T_SNONCE, T_CNONCE, reason);
}

/* rejected_as — message does not verify and the reason is the expected code. */
static bool rejected_as(const cJSON *m, const char *code) {
    const char *reason;
    int v = verify_std(m, &reason);
    if (v || strcmp(reason, code) != 0)
        printf("    verify=%d reason=%s, expected reject %s\n", v, reason, code);
    return !v && strcmp(reason, code) == 0;
}

/* auth_of — the "auth" object of a signed message. */
static cJSON *auth_of(cJSON *m) { return cJSON_GetObjectItemCaseSensitive(m, "auth"); }

/* set_str — replace (or add) string member k of object o. */
static void set_str(cJSON *o, const char *k, const char *v) {
    cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddStringToObject(o, k, v);
}

/* test_helpers — SHA-256, base64 and hex helpers against published vectors. */
static void test_helpers(void) {
    t_section("helpers: sha256 / base64 / hex");
    char h[65];
    fp_auth_sha256_hex("", 0, h);
    CHECK(strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")
          == 0, "sha256(\"\")");
    fp_auth_sha256_hex("abc", 3, h);
    CHECK(strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
          == 0, "sha256(\"abc\")");
    CHECK(strlen(h) == 64, "64 hex chars");

    static const char *plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    static const char *b64[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=",
                                "Zm9vYmFy"};
    for (int i = 0; i < 7; i++) {
        char *e = fp_auth_base64_encode((const uint8_t *)plain[i], strlen(plain[i]));
        CHECK(e && strcmp(e, b64[i]) == 0, "base64(\"%s\") = %s", plain[i], e ? e : "?");
        free(e);
    }
    uint8_t ff[16];
    memset(ff, 0xff, sizeof ff);
    char *e = fp_auth_base64_encode(ff, sizeof ff);
    CHECK(e && strcmp(e, "/////////////////////w==") == 0, "16 x 0xff -> 24 chars");
    free(e);

    uint8_t out[4];
    CHECK(fp_auth_hex_decode("00ff7F80", out, 4) == 4 && out[0] == 0x00 &&
          out[1] == 0xff && out[2] == 0x7f && out[3] == 0x80, "hex decode mixed case");
    CHECK(fp_auth_hex_decode("", out, 4) == 0, "empty hex -> 0 bytes");
    CHECK(fp_auth_hex_decode("abc", out, 4) == -1, "odd length rejected");
    CHECK(fp_auth_hex_decode("0011223344", out, 4) == -1, "longer than outcap rejected");
    CHECK(fp_auth_hex_decode("zz", out, 4) == -1, "non-hex rejected");
    CHECK(fp_auth_hex_decode("00gg", out, 4) == -1, "non-hex pair after a good one");
}

/* test_canon — canonical JSON: ordering, escaping, numbers, containers. */
static void test_canon(void) {
    t_section("canonicalisation");
    CHECK(canon_is("{}", "{}"), "empty object");
    CHECK(canon_is("[]", "[]"), "empty array");
    CHECK(canon_is("{\"b\":1,\"a\":2}", "{\"a\":2,\"b\":1}"), "keys sorted");
    CHECK(canon_is("{\"aa\":1,\"a\":2,\"B\":3,\"A\":4}",
                   "{\"A\":4,\"B\":3,\"a\":2,\"aa\":1}"), "byte order, prefix first");
    CHECK(canon_is("{\"z\":{\"y\":1,\"x\":[{\"d\":1,\"c\":2}]},\"a\":null}",
                   "{\"a\":null,\"z\":{\"x\":[{\"c\":2,\"d\":1}],\"y\":1}}"),
          "nested objects sorted, also inside arrays");
    CHECK(canon_is("[3,1,2,\"b\",\"a\"]", "[3,1,2,\"b\",\"a\"]"), "arrays keep order");
    CHECK(canon_is(" { \"a\" : [ 1 , 2 ] ,\n\t\"b\" : true } ",
                   "{\"a\":[1,2],\"b\":true}"), "whitespace removed");
    CHECK(canon_is("[true,false,null]", "[true,false,null]"), "literals");
    CHECK(canon_is("\"plain\"", "\"plain\""), "string root");
    CHECK(canon_is("{\"\":1}", "{\"\":1}"), "empty key");
    char *c = fp_auth_canon_build(NULL);
    CHECK(c && strcmp(c, "null") == 0, "NULL node -> null");
    free(c);

    /* String escaping: only quote, backslash and C0 controls are escaped. */
    CHECK(canon_is("\"a\\\"b\\\\c\"", "\"a\\\"b\\\\c\""), "quote and backslash");
    CHECK(canon_is("\"\\b\\f\\n\\r\\t\"", "\"\\b\\f\\n\\r\\t\""), "short escapes");
    CHECK(canon_is("\"\\u0001\\u001f\"", "\"\\u0001\\u001f\""), "other controls \\u00xx");
    CHECK(canon_is("\"a/b\"", "\"a/b\""), "slash not escaped");
    CHECK(canon_is("\"a\\/b\"", "\"a/b\""), "escaped slash normalised");
    CHECK(canon_is("\"\\u007f\"", "\"\x7f\""), "DEL copied verbatim");
    CHECK(canon_is("\"\\u00e4\\u20ac\"", "\"\xc3\xa4\xe2\x82\xac\""),
          "non-ASCII as UTF-8, not \\u");
    CHECK(canon_is("\"\xc3\xa4\"", "\"\xc3\xa4\""), "raw UTF-8 passes through");
    CHECK(canon_is("{\"k\\n\":1}", "{\"k\\n\":1}"), "keys are escaped too");
    CHECK(canon_is("{\"\xc3\xa4\":1,\"z\":2,\"a\":3}", "{\"a\":3,\"z\":2,\"\xc3\xa4\":1}"),
          "UTF-8 keys sort after ASCII");

    /* Numbers: integers short, floats in the shortest round-trip form. */
    CHECK(canon_num_is(0, "0"), "zero");
    CHECK(canon_num_is(3.0, "3"), "3.0 -> 3");
    CHECK(canon_num_is(-17, "-17"), "negative integer");
    CHECK(canon_num_is(1718370040000.0, "1718370040000"), "ms timestamp");
    CHECK(canon_num_is(1e15, "1000000000000000"), "1e15 still plain");
    CHECK(canon_num_is(9007199254740992.0, "9007199254740992"), "2^53");
    CHECK(canon_num_is(4294967295.0, "4294967295"), "u32 max");
    CHECK(canon_num_is(34.47, "34.47"), "34.47 (not 34.469999999999999)");
    CHECK(canon_num_is(0.1, "0.1"), "0.1");
    CHECK(canon_num_is(-1.5, "-1.5"), "-1.5");
    CHECK(canon_num_is(3.2, "3.2"), "3.2");
    CHECK(canon_num_is(0.1 + 0.2, "0.30000000000000004"), "needs 17 digits");
    CHECK(canon_num_is(1.0 / 3.0, "0.3333333333333333"), "needs 16 digits");
    CHECK(canon_num_is(2.5e-7, "2.5e-07"), "small exponent form");
    CHECK(canon_num_is(1.5e300, "1.5e+300"), "huge value (no integer conversion)");
    CHECK(canon_num_is(-1.5e300, "-1.5e+300"), "huge negative value");
    CHECK(canon_is("[1e2,1.0,10,1E1]", "[100,1,10,10]"), "integer spellings unify");

    /* Deep nesting: the recursive writer copes with what the parser accepts. */
    char deep[2 * 400 + 2];
    memset(deep, '[', 400);
    memset(deep + 400, ']', 400);
    deep[800] = '\0';
    cJSON *dn = cJSON_Parse(deep);
    c = fp_auth_canon_build(dn);
    CHECK(dn && c && strcmp(c, deep) == 0, "400 nested arrays");
    free(c);
    cJSON_Delete(dn);

    /* Long strings force the buffer to grow several times. */
    char *big = malloc(70000);
    memset(big, 'x', 69999);
    big[0] = '"'; big[69998] = '"'; big[69999] = '\0';
    CHECK(canon_is(big, big), "70 kB string");
    free(big);
}

/* test_body_hash — which members the body hash covers. */
static void test_body_hash(void) {
    t_section("body hash");
    char h[65];
    hash_of("{\"v\":2,\"type\":\"command\",\"ts\":1718370040000,\"msg_id\":\"cmd-7\","
            "\"command\":\"set_state\",\"target_state\":\"On\"}", h);
    CHECK(strcmp(h, EXP_BH) == 0, "golden body hash from JSON text");
    hash_of("{\"target_state\":\"On\",\"command\":\"set_state\"}", h);
    CHECK(strcmp(h, EXP_BH) == 0, "envelope members do not enter the hash");
    CHECK(same_hash("{\"a\":1,\"b\":2}", "{ \"b\" : 2, \"a\" : 1 }"),
          "member order and whitespace are irrelevant");
    CHECK(same_hash("{\"a\":1}",
                    "{\"a\":1,\"v\":9,\"type\":\"x\",\"serial\":\"s\",\"ts\":5,"
                    "\"msg_id\":\"m\",\"in_reply_to\":\"r\",\"auth\":{\"mac\":\"q\"}}"),
          "all seven envelope keys are stripped");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":2}"), "value change changes the hash");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":\"1\"}"), "number vs string differ");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":1,\"b\":null}"), "added null member differs");
    CHECK(!same_hash("{\"a\":[1,2]}", "{\"a\":[2,1]}"), "array order matters");
    CHECK(!same_hash("{\"a\":{\"auth\":1}}", "{\"a\":{}}"),
          "envelope names are only stripped at the top level");

    /* Only the EXACT envelope names are outside the hash. A member that differs
     * in case ("Serial", "Auth", "MSG_ID") is ordinary body content: it must be
     * covered, otherwise it could be added to a signed message unnoticed. */
    CHECK(!same_hash("{\"a\":1}", "{\"a\":1,\"Serial\":\"evil\"}"), "\"Serial\" is body");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":1,\"Auth\":{\"x\":1}}"), "\"Auth\" is body");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":1,\"MSG_ID\":\"m\"}"), "\"MSG_ID\" is body");
    CHECK(!same_hash("{\"a\":1}", "{\"a\":1,\"In_Reply_To\":\"m\"}"), "\"In_Reply_To\"");
    CHECK(!same_hash("{\"a\":1,\"type\":\"t\"}", "{\"a\":1,\"type\":\"t\",\"TYPE\":\"u\"}"),
          "\"TYPE\" next to \"type\" is body");
    CHECK(!same_hash("{\"a\":1,\"ts\":1}", "{\"TS\":2,\"a\":1,\"ts\":1}"),
          "\"TS\" in front of \"ts\" is body");

    fp_auth_body_hash_build(NULL, h);
    CHECK(h[0] == '\0', "NULL message -> no hash (empty string)");
}

/* test_sign — shape of the auth block and re-signing. */
static void test_sign(void) {
    t_section("sign");
    cJSON *m = golden_msg();
    cJSON *a = auth_of(m);
    CHECK(cJSON_IsObject(a) && cJSON_GetArraySize(a) == 3, "auth = {kid,seq,mac}");
    CHECK(strcmp(t_str(a, "kid"), "1") == 0 && t_num(a, "seq", 0) == 1, "kid/seq");
    CHECK(strcmp(t_str(a, "mac"), EXP_MAC) == 0, "golden MAC");
    CHECK(strlen(t_str(a, "mac")) == 24, "128-bit MAC = 24 base64 chars");

    /* Signing again replaces the block (exactly one "auth") and is stable. */
    CHECK(fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID, T_SNONCE,
                               T_CNONCE), "re-sign succeeds");
    CHECK(t_count_key(m, "auth") == 1, "one auth member after re-sign");
    CHECK(strcmp(t_str(auth_of(m), "mac"), EXP_MAC) == 0, "old auth not hashed in");
    CHECK(fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 2, "s2c", T_DID, T_SNONCE,
                               T_CNONCE), "sign with seq 2");
    CHECK(strcmp(t_str(auth_of(m), "mac"), EXP_MAC) != 0, "seq is part of the MAC");
    const char *reason;
    CHECK(verify_std(m, &reason) == 1, "seq-2 message verifies (%s)", reason);
    cJSON_Delete(m);

    /* Sequence formatting must agree between signer ("%ld") and verifier. */
    static const long seqs[] = {0, 1, -1, 999999, 2147483647L};
    for (size_t i = 0; i < sizeof seqs / sizeof seqs[0]; i++) {
        m = golden_msg();
        fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", seqs[i], "s2c", T_DID,
                             T_SNONCE, T_CNONCE);
        CHECK(verify_std(m, &reason) == 1, "seq %ld round trip (%s)", seqs[i], reason);
        cJSON_Delete(m);
    }

    /* NULL client nonce is the empty nonce (hello not sent yet). */
    m = golden_msg();
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID, T_SNONCE, NULL);
    reason = "-";
    CHECK(fp_auth_message_verify(m, T_KEY, sizeof T_KEY, "1", "s2c", T_DID, T_SNONCE,
                                 "", &reason) == 1, "NULL nonce == \"\" (%s)", reason);
    CHECK(!verify_std(m, &reason), "and differs from a real nonce");
    cJSON_Delete(m);

    /* A message without any envelope/body still signs and verifies. */
    m = cJSON_CreateObject();
    CHECK(fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID, T_SNONCE,
                               T_CNONCE), "empty message signs");
    CHECK(verify_std(m, &reason) == 1, "empty message verifies");
    cJSON_Delete(m);

    CHECK(!fp_auth_message_sign(NULL, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID,
                                T_SNONCE, T_CNONCE), "NULL message is not signed");
}

/* test_verify_tamper — any change to signed content must break the MAC. */
static void test_verify_tamper(void) {
    t_section("verify: tampered message content");
    const char *reason;
    cJSON *m = golden_msg();
    CHECK(verify_std(m, &reason) == 1, "untouched golden message verifies");
    cJSON_Delete(m);

    /* Envelope fields. */
    m = golden_msg();
    cJSON_DeleteItemFromObjectCaseSensitive(m, "v");
    cJSON_AddNumberToObject(m, "v", 1);
    CHECK(rejected_as(m, "mac_mismatch"), "v changed"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "type", "dp_write");
    CHECK(rejected_as(m, "mac_mismatch"), "type changed"); cJSON_Delete(m);
    m = golden_msg();
    cJSON_DeleteItemFromObjectCaseSensitive(m, "ts");
    cJSON_AddNumberToObject(m, "ts", 1718370040001.0);
    CHECK(rejected_as(m, "mac_mismatch"), "ts changed by 1 ms"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "ts");
    CHECK(rejected_as(m, "mac_mismatch"), "ts removed"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "msg_id", "cmd-8");
    CHECK(rejected_as(m, "mac_mismatch"), "msg_id changed"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "msg_id");
    CHECK(rejected_as(m, "mac_mismatch"), "msg_id removed"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "in_reply_to", "x");
    CHECK(rejected_as(m, "mac_mismatch"), "in_reply_to added"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "serial", T_SERIAL);
    CHECK(rejected_as(m, "mac_mismatch"), "serial added"); cJSON_Delete(m);
    /* Moving a value between two envelope fields must not go unnoticed. */
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "msg_id");
    set_str(m, "in_reply_to", "cmd-7");
    CHECK(rejected_as(m, "mac_mismatch"), "msg_id moved to in_reply_to");
    cJSON_Delete(m);

    /* Body. */
    m = golden_msg(); set_str(m, "target_state", "Off");
    CHECK(rejected_as(m, "mac_mismatch"), "body value changed"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "target_state", "on");
    CHECK(rejected_as(m, "mac_mismatch"), "body value case changed"); cJSON_Delete(m);
    m = golden_msg(); cJSON_AddNumberToObject(m, "duration_steps", 10);
    CHECK(rejected_as(m, "mac_mismatch"), "body member added"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "target_state");
    CHECK(rejected_as(m, "mac_mismatch"), "body member removed"); cJSON_Delete(m);
    m = golden_msg(); cJSON_AddStringToObject(m, "command", "restart");
    CHECK(rejected_as(m, "mac_mismatch"), "duplicate body key appended");
    cJSON_Delete(m);
    m = golden_msg(); cJSON_AddStringToObject(m, "Serial", "x");
    CHECK(rejected_as(m, "mac_mismatch"), "case-variant envelope name added");
    cJSON_Delete(m);
    m = golden_msg(); cJSON_AddObjectToObject(m, "Auth");
    CHECK(rejected_as(m, "mac_mismatch"), "\"Auth\" member added"); cJSON_Delete(m);

    /* The same checks on the wire text (parse path), incl. duplicate keys placed
     * in FRONT of the genuine member, where a first-match lookup would pick them. */
    m = golden_msg();
    char *wire = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    cJSON *p = cJSON_Parse(wire);
    CHECK(verify_std(p, &reason) == 1, "wire text of the golden message verifies");
    cJSON_Delete(p);
    char buf[1024];
    snprintf(buf, sizeof buf, "{\"command\":\"restart\",%s", wire + 1);
    p = cJSON_Parse(buf);
    CHECK(p && rejected_as(p, "mac_mismatch"), "duplicate \"command\" in front");
    cJSON_Delete(p);
    snprintf(buf, sizeof buf, "{\"msg_id\":\"other\",%s", wire + 1);
    p = cJSON_Parse(buf);
    CHECK(p && rejected_as(p, "mac_mismatch"), "duplicate \"msg_id\" in front");
    cJSON_Delete(p);
    snprintf(buf, sizeof buf, "{\"auth\":{\"kid\":\"1\",\"seq\":9,\"mac\":\"%s\"},%s",
             EXP_MAC, wire + 1);
    p = cJSON_Parse(buf);
    CHECK(p && !verify_std(p, &reason), "second auth block in front (other seq)");
    cJSON_Delete(p);
    free(wire);
}

/* test_verify_auth_block — malformed / manipulated "auth" member. */
static void test_verify_auth_block(void) {
    t_section("verify: auth block");
    cJSON *m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "auth");
    CHECK(rejected_as(m, "missing_auth"), "no auth"); cJSON_Delete(m);
    m = golden_msg(); set_str(m, "auth", EXP_MAC);
    CHECK(rejected_as(m, "missing_auth"), "auth is a string"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "auth");
    cJSON_AddNullToObject(m, "auth");
    CHECK(rejected_as(m, "missing_auth"), "auth is null"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "auth");
    cJSON_AddArrayToObject(m, "auth");
    CHECK(rejected_as(m, "missing_auth"), "auth is an array"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(m, "auth");
    cJSON_AddObjectToObject(m, "auth");
    CHECK(rejected_as(m, "kid_mismatch"), "auth is {}"); cJSON_Delete(m);
    CHECK(rejected_as(NULL, "missing_auth"), "NULL message");

    m = golden_msg(); set_str(auth_of(m), "kid", "2");
    CHECK(rejected_as(m, "kid_mismatch"), "other kid"); cJSON_Delete(m);
    m = golden_msg(); set_str(auth_of(m), "kid", "");
    CHECK(rejected_as(m, "kid_mismatch"), "empty kid"); cJSON_Delete(m);
    m = golden_msg(); set_str(auth_of(m), "kid", "1 ");
    CHECK(rejected_as(m, "kid_mismatch"), "kid with trailing blank"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "kid");
    CHECK(rejected_as(m, "kid_mismatch"), "kid missing"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "kid");
    cJSON_AddNumberToObject(auth_of(m), "kid", 1);
    CHECK(rejected_as(m, "kid_mismatch"), "numeric kid"); cJSON_Delete(m);

    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "seq");
    CHECK(rejected_as(m, "bad_seq"), "seq missing"); cJSON_Delete(m);
    m = golden_msg(); set_str(auth_of(m), "seq", "1");
    CHECK(rejected_as(m, "bad_seq"), "seq as string"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "seq");
    cJSON_AddNumberToObject(auth_of(m), "seq", 2);
    CHECK(rejected_as(m, "mac_mismatch"), "seq raised (MAC covers seq)"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "seq");
    cJSON_AddNumberToObject(auth_of(m), "seq", 0);
    CHECK(rejected_as(m, "mac_mismatch"), "seq lowered"); cJSON_Delete(m);

    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "mac");
    CHECK(rejected_as(m, "bad_mac"), "mac missing"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "mac");
    cJSON_AddNumberToObject(auth_of(m), "mac", 5);
    CHECK(rejected_as(m, "bad_mac"), "numeric mac"); cJSON_Delete(m);
    m = golden_msg(); cJSON_DeleteItemFromObjectCaseSensitive(auth_of(m), "mac");
    cJSON_AddNullToObject(auth_of(m), "mac");
    CHECK(rejected_as(m, "bad_mac"), "null mac"); cJSON_Delete(m);

    static const char *bad_macs[] = {
        "",                              /* empty                              */
        "QsNu1LP0C0yOt5Gvftvbzg=",       /* padding truncated                  */
        "QsNu1LP0C0yOt5Gvftvbzg",        /* padding removed                    */
        "QsNu1LP0C0yOt5Gvftvb",          /* truncated to 15 bytes              */
        "QsNu",                          /* 3-byte prefix                      */
        "QsNu1LP0C0yOt5Gvftvbzg==A",     /* trailing garbage                   */
        "QsNu1LP0C0yOt5Gvftvbzg==\n",    /* trailing newline                   */
        " QsNu1LP0C0yOt5Gvftvbzg==",     /* leading blank                      */
        "qsNu1LP0C0yOt5Gvftvbzg==",      /* first char case-flipped            */
        "QsNu1LP0C0yOt5Gvftvbzh==",      /* last significant char changed      */
        "QsNu1LP0C0yOt5Gvftvbzw==",      /* only non-significant bits differ   */
        "!!!!not base64 at all!!!",      /* garbage                            */
        "AAAAAAAAAAAAAAAAAAAAAA==",      /* all-zero MAC                       */
        "42c36ed4b3f40b4c8eb791af7edbdbce", /* right bytes, hex instead of b64 */
    };
    for (size_t i = 0; i < sizeof bad_macs / sizeof bad_macs[0]; i++) {
        m = golden_msg(); set_str(auth_of(m), "mac", bad_macs[i]);
        CHECK(rejected_as(m, "mac_mismatch"), "mac \"%s\"", bad_macs[i]);
        cJSON_Delete(m);
    }
    /* Extra members inside auth are not covered by anything — they must at
     * least not turn a valid message invalid or crash. */
    m = golden_msg(); cJSON_AddStringToObject(auth_of(m), "alg", "none");
    const char *reason;
    CHECK(verify_std(m, &reason) == 1, "unknown auth member is ignored");
    cJSON_Delete(m);
}

/* test_verify_context — the MAC is bound to key, direction, device and nonces. */
static void test_verify_context(void) {
    t_section("verify: key and session context");
    cJSON *m = golden_msg();
    const char *r = "-";
    uint8_t k2[32];
    memcpy(k2, T_KEY, 32); k2[31] ^= 0x01;
    CHECK(!fp_auth_message_verify(m, k2, 32, "1", "s2c", T_DID, T_SNONCE, T_CNONCE, &r)
          && strcmp(r, "mac_mismatch") == 0, "key differs in one bit");
    memcpy(k2, T_KEY, 32); k2[0] ^= 0x80;
    CHECK(!fp_auth_message_verify(m, k2, 32, "1", "s2c", T_DID, T_SNONCE, T_CNONCE, &r),
          "key differs in the first bit");
    CHECK(!fp_auth_message_verify(m, T_KEY, 31, "1", "s2c", T_DID, T_SNONCE, T_CNONCE,
                                  &r), "key one byte short");
    CHECK(!fp_auth_message_verify(m, T_KEY, 16, "1", "s2c", T_DID, T_SNONCE, T_CNONCE,
                                  &r), "half key");
    memset(k2, 0, 32);
    CHECK(!fp_auth_message_verify(m, k2, 32, "1", "s2c", T_DID, T_SNONCE, T_CNONCE, &r),
          "all-zero key");
    /* Reflection: an s2c frame must not be accepted as c2s and vice versa. */
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "c2s", T_DID, T_SNONCE, T_CNONCE,
                                  &r), "direction c2s");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "S2C", T_DID, T_SNONCE, T_CNONCE,
                                  &r), "direction is case-sensitive");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", "esp32-a1b2c3d4e5f7",
                                  T_SNONCE, T_CNONCE, &r), "other device id");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", "", T_SNONCE, T_CNONCE, &r),
          "empty device id");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID,
                                  "9f3aK2pL0xQ7sV4nB1dC8h==", T_CNONCE, &r),
          "other server nonce");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, "", T_CNONCE, &r),
          "empty server nonce");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, T_SNONCE,
                                  "Yt8m1Q5fT3oQh2bJ0a9w7x==", &r), "other client nonce");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, T_SNONCE, NULL, &r),
          "missing client nonce");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, T_CNONCE, T_SNONCE,
                                  &r), "nonces swapped");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "2", "s2c", T_DID, T_SNONCE, T_CNONCE,
                                  &r) && strcmp(r, "kid_mismatch") == 0,
          "other expected kid");
    CHECK(fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, T_SNONCE, T_CNONCE,
                                 &r) == 1, "message itself is still intact");
    cJSON_Delete(m);

    /* A c2s frame signed by the device verifies only as c2s. */
    m = cJSON_Parse("{\"v\":2,\"type\":\"ota_check\",\"ts\":7,\"msg_id\":\"chk-1\","
                    "\"current_version\":\"2.0.0\"}");
    fp_auth_message_sign(m, T_KEY, 32, "1", 1, "c2s", T_DID, T_SNONCE, T_CNONCE);
    CHECK(fp_auth_message_verify(m, T_KEY, 32, "1", "c2s", T_DID, T_SNONCE, T_CNONCE,
                                 &r) == 1, "c2s round trip");
    CHECK(!fp_auth_message_verify(m, T_KEY, 32, "1", "s2c", T_DID, T_SNONCE, T_CNONCE,
                                  &r), "c2s frame replayed as s2c");
    cJSON_Delete(m);
}

/* test_replay — the strictly-increasing sequence window. */
static void test_replay(void) {
    t_section("replay counter");
    fp_replay_t r;
    fp_replay_reset(&r);
    CHECK(!fp_replay_check(&r, 0), "seq 0 is never valid");
    CHECK(!fp_replay_check(&r, -1), "negative seq");
    CHECK(!fp_replay_check(&r, LONG_MIN), "LONG_MIN");
    CHECK(fp_replay_check(&r, 1), "first seq 1");
    CHECK(!fp_replay_check(&r, 1), "1 again");
    CHECK(!fp_replay_check(&r, 0), "0 after 1");
    CHECK(fp_replay_check(&r, 2), "2");
    CHECK(fp_replay_check(&r, 10), "gap to 10");
    CHECK(!fp_replay_check(&r, 9), "9 after 10 (reordered)");
    CHECK(!fp_replay_check(&r, 3), "3 after 10 (skipped number is lost)");
    CHECK(!fp_replay_check(&r, 10), "10 again");
    CHECK(r.last == 10, "rejects do not move the window");
    CHECK(fp_replay_check(&r, 11), "11");
    CHECK(fp_replay_check(&r, LONG_MAX), "LONG_MAX accepted once");
    CHECK(!fp_replay_check(&r, LONG_MAX), "LONG_MAX again");
    CHECK(!fp_replay_check(&r, 12), "nothing above LONG_MAX");
    fp_replay_reset(&r);
    CHECK(r.last == 0 && fp_replay_check(&r, 1), "reset reopens the window");
    fp_replay_t r2 = {0};
    CHECK(fp_replay_check(&r2, 1) && fp_replay_check(&r, 2), "windows are independent");
}

int main(void) {
    test_helpers();
    test_canon();
    test_body_hash();
    test_sign();
    test_verify_tamper();
    test_verify_auth_block();
    test_verify_context();
    test_replay();
    return t_done("AUTH NEGATIVE TEST");
}
