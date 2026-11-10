// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host unit test of fp_envelope: building the wire envelope around a body and
 * classifying received messages by "type". Build: run_host_tests.sh. */
#include "fp_envelope.h"
#include "fountain_msgs.h"

#include "test_common.h"

/* body_ab — small two-field body {"a":1,"b":"x"} (consumed by the build). */
static cJSON *body_ab(void) {
    cJSON *b = cJSON_CreateObject();
    cJSON_AddNumberToObject(b, "a", 1);
    cJSON_AddStringToObject(b, "b", "x");
    return b;
}

/* type_of_text — fp_envelope_type of a JSON text (FP_MSG_COUNT when unparsable). */
static fp_msg_type_t type_of_text(const char *json) {
    cJSON *m = cJSON_Parse(json);
    fp_msg_type_t t = fp_envelope_type(m);
    cJSON_Delete(m);
    return t;
}

/* test_build_all_types — every known type yields v/type/ts from the meta table
 * and classifies back to itself, also after a print/parse round trip. */
static void test_build_all_types(void) {
    t_section("build: every message type");
    for (int i = 0; i < FP_MSG_COUNT; i++) {
        fp_msg_type_t t = (fp_msg_type_t)i;
        const fp_msg_meta_t *meta = fp_msg_meta(t);
        cJSON *m = fp_envelope_build(t, body_ab(), T_SERIAL, "id-1", "req-9", 1234);
        CHECK(m != NULL, "type %d builds", i);
        if (!m) continue;
        CHECK(t_num(m, "v", -1) == meta->wire, "%s: v=%d", meta->name, meta->wire);
        CHECK(strcmp(t_str(m, "type"), meta->name) == 0, "%s: type name", meta->name);
        CHECK(fp_envelope_type(m) == t, "%s: classifies back", meta->name);
        char *txt = cJSON_PrintUnformatted(m);
        CHECK(txt && type_of_text(txt) == t, "%s: survives print/parse", meta->name);
        free(txt);
        cJSON_Delete(m);
    }
}

/* test_build_fields — optional envelope strings, timestamp values, body move. */
static void test_build_fields(void) {
    t_section("build: envelope fields and body relocation");
    cJSON *m = fp_envelope_build(FP_MSG_HEARTBEAT, body_ab(), T_SERIAL, "id-1",
                                 "req-9", 1718370040000LL);
    CHECK(strcmp(t_str(m, "serial"), T_SERIAL) == 0, "serial present");
    CHECK(strcmp(t_str(m, "msg_id"), "id-1") == 0, "msg_id present");
    CHECK(strcmp(t_str(m, "in_reply_to"), "req-9") == 0, "in_reply_to present");
    CHECK(t_num(m, "ts", 0) == 1718370040000.0, "ts exact");
    CHECK(t_num(m, "a", 0) == 1 && strcmp(t_str(m, "b"), "x") == 0, "body moved");
    CHECK(cJSON_GetArraySize(m) == 8, "exactly 6 envelope + 2 body members");
    CHECK(!t_has(m, "auth"), "envelope is unsigned");
    char *txt = cJSON_PrintUnformatted(m);
    CHECK(txt && strstr(txt, "\"ts\":1718370040000") != NULL,
          "ts printed as plain integer: %s", txt ? txt : "(null)");
    free(txt);
    cJSON_Delete(m);

    m = fp_envelope_build(FP_MSG_HEARTBEAT, body_ab(), NULL, NULL, NULL, 0);
    CHECK(m && !t_has(m, "serial") && !t_has(m, "msg_id") && !t_has(m, "in_reply_to"),
          "NULL strings are omitted");
    CHECK(t_has(m, "ts") && t_num(m, "ts", -1) == 0, "ts=0 (clock not set) is kept");
    CHECK(cJSON_GetArraySize(m) == 5, "v,type,ts + 2 body members");
    cJSON_Delete(m);

    m = fp_envelope_build(FP_MSG_OTA_NONE, NULL, T_SERIAL, NULL, NULL, 5);
    CHECK(m && cJSON_GetArraySize(m) == 4, "NULL body -> envelope only");
    cJSON_Delete(m);

    m = fp_envelope_build(FP_MSG_OTA_NONE, cJSON_CreateObject(), NULL, NULL, NULL, -1);
    CHECK(m && cJSON_GetArraySize(m) == 3, "empty body -> v,type,ts");
    CHECK(t_num(m, "ts", 0) == -1, "negative ts passes through unchanged");
    cJSON_Delete(m);

    m = fp_envelope_build(FP_MSG_HEARTBEAT, body_ab(), "", "", "", 1);
    CHECK(m && t_has(m, "serial") && t_has(m, "msg_id") && t_has(m, "in_reply_to"),
          "empty strings are emitted (only NULL omits)");
    cJSON_Delete(m);

    /* Nested containers are relocated as a whole, order of the body kept. */
    cJSON *b = cJSON_CreateObject();
    cJSON *dp = cJSON_AddObjectToObject(b, "dp");
    cJSON_AddNumberToObject(dp, "P", 3.25);
    cJSON *arr = cJSON_AddArrayToObject(b, "list");
    cJSON_AddItemToArray(arr, cJSON_CreateString("one"));
    cJSON_AddItemToArray(arr, cJSON_CreateNull());
    cJSON_AddBoolToObject(b, "flag", true);
    m = fp_envelope_build(FP_MSG_DP_REPORT, b, T_SERIAL, NULL, NULL, 1);
    const cJSON *mdp = cJSON_GetObjectItemCaseSensitive(m, "dp");
    const cJSON *ml = cJSON_GetObjectItemCaseSensitive(m, "list");
    CHECK(cJSON_IsObject(mdp) && t_num(mdp, "P", 0) == 3.25, "nested object moved");
    CHECK(cJSON_IsArray(ml) && cJSON_GetArraySize(ml) == 2, "nested array moved");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "flag")), "bool moved");
    char *t2 = cJSON_PrintUnformatted(m);
    const char *pd = t2 ? strstr(t2, "\"dp\"") : NULL;
    const char *pl = t2 ? strstr(t2, "\"list\"") : NULL;
    const char *pf = t2 ? strstr(t2, "\"flag\"") : NULL;
    CHECK(pd && pl && pf && pd < pl && pl < pf, "body member order preserved");
    free(t2);
    cJSON_Delete(m);
}

/* test_build_rejects — unknown type ids and odd bodies. */
static void test_build_rejects(void) {
    t_section("build: rejects and odd input");
    CHECK(fp_envelope_build(FP_MSG_COUNT, body_ab(), T_SERIAL, NULL, NULL, 1) == NULL,
          "FP_MSG_COUNT is not a type (body is consumed)");
    CHECK(fp_envelope_build((fp_msg_type_t)999, body_ab(), NULL, NULL, NULL, 1) == NULL,
          "out-of-range id rejected");
    CHECK(fp_envelope_build(FP_MSG_COUNT, NULL, NULL, NULL, NULL, 1) == NULL,
          "unknown type with NULL body");

    /* A body member named like an envelope key must not hide the envelope:
     * lookups (first match) and the classifier still see the real type. */
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "type", "command");
    cJSON_AddNumberToObject(b, "v", 77);
    cJSON *m = fp_envelope_build(FP_MSG_HEARTBEAT, b, NULL, NULL, NULL, 1);
    CHECK(m && fp_envelope_type(m) == FP_MSG_HEARTBEAT, "envelope type wins");
    CHECK(t_num(m, "v", 0) == 2, "envelope v wins");
    cJSON_Delete(m);

    /* A non-object body has nameless children: nothing is attached, nothing
     * leaks (checked by the sanitizer build), the envelope is still valid. */
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(arr, cJSON_CreateString("two"));
    m = fp_envelope_build(FP_MSG_HEARTBEAT, arr, NULL, NULL, NULL, 1);
    CHECK(m && cJSON_GetArraySize(m) == 3, "array body contributes no members");
    cJSON_Delete(m);

    /* Large body: 5000 members are all relocated. */
    b = cJSON_CreateObject();
    char key[16];
    for (int i = 0; i < 5000; i++) {
        snprintf(key, sizeof key, "k%04d", i);
        cJSON_AddNumberToObject(b, key, i);
    }
    m = fp_envelope_build(FP_MSG_DP_REPORT, b, T_SERIAL, NULL, NULL, 1);
    CHECK(m && cJSON_GetArraySize(m) == 5004, "5000 body members + 4 envelope");
    CHECK(t_num(m, "k0000", -1) == 0 && t_num(m, "k4999", -1) == 4999, "ends intact");
    cJSON_Delete(m);
}

/* test_type_classifier — fp_envelope_type on malformed input. */
static void test_type_classifier(void) {
    t_section("type: classification of received messages");
    CHECK(fp_envelope_type(NULL) == FP_MSG_COUNT, "NULL message");
    CHECK(type_of_text("{}") == FP_MSG_COUNT, "missing type");
    CHECK(type_of_text("{\"type\":5}") == FP_MSG_COUNT, "numeric type");
    CHECK(type_of_text("{\"type\":null}") == FP_MSG_COUNT, "null type");
    CHECK(type_of_text("{\"type\":true}") == FP_MSG_COUNT, "bool type");
    CHECK(type_of_text("{\"type\":[\"command\"]}") == FP_MSG_COUNT, "array type");
    CHECK(type_of_text("{\"type\":{\"x\":\"command\"}}") == FP_MSG_COUNT, "object type");
    CHECK(type_of_text("{\"type\":\"\"}") == FP_MSG_COUNT, "empty type");
    CHECK(type_of_text("{\"type\":\"no_such_type\"}") == FP_MSG_COUNT, "unknown name");
    CHECK(type_of_text("{\"type\":\"Command\"}") == FP_MSG_COUNT, "names are case-sensitive");
    CHECK(type_of_text("{\"type\":\"command \"}") == FP_MSG_COUNT, "trailing blank");
    CHECK(type_of_text("{\"TYPE\":\"command\"}") == FP_MSG_COUNT, "key is case-sensitive");
    CHECK(type_of_text("[{\"type\":\"command\"}]") == FP_MSG_COUNT, "array root");
    CHECK(type_of_text("\"command\"") == FP_MSG_COUNT, "string root");
    CHECK(type_of_text("42") == FP_MSG_COUNT, "number root");
    CHECK(type_of_text("null") == FP_MSG_COUNT, "null root");
    CHECK(type_of_text("{\"type\":\"command\"}") == FP_MSG_COMMAND, "plain command");
    CHECK(type_of_text("{\"x\":{\"type\":\"command\"}}") == FP_MSG_COUNT,
          "nested type is not the message type");
    CHECK(type_of_text("{\"type\":\"dp_read\",\"type\":\"command\"}") == FP_MSG_DP_READ,
          "duplicate key: first one decides");
}

int main(void) {
    test_build_all_types();
    test_build_fields();
    test_build_rejects();
    test_type_classifier();
    return t_done("ENVELOPE TEST");
}
