// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host unit test of the generated message layer (fountain_msgs): the meta
 * table, and for every message with a body struct the parse/build round trip,
 * required-member rejects and tolerance of wrongly typed optional members.
 * Build: run_host_tests.sh. */
#include "fountain_msgs.h"

#include "test_common.h"

/* ---- meta table ---------------------------------------------------------- */

/* Expected wire contract (name, direction, auth class, envelope version,
 * request flag, response type) — must match the server's message table. */
typedef struct {
    fp_msg_type_t t;
    int           wire_id;
    const char   *name;
    fp_dir_t      dir;
    fp_auth_t     auth;
    int           v;
    bool          req;
    fp_msg_type_t rsp;
} meta_exp_t;

static const meta_exp_t META[] = {
    {FP_MSG_HELLO, 0, "hello", FP_DIR_C2S, FP_AUTH_NONE, 1, true, FP_MSG_HELLO_ACK},
    {FP_MSG_HELLO_ACK, 1, "hello_ack", FP_DIR_S2C, FP_AUTH_NONE, 1, false, FP_MSG_COUNT},
    {FP_MSG_PROTOCOL_MISMATCH, 2, "protocol_mismatch", FP_DIR_C2S, FP_AUTH_NONE, 1,
     false, FP_MSG_COUNT},
    {FP_MSG_OTA_CHECK, 3, "ota_check", FP_DIR_C2S, FP_AUTH_SESSION, 2, true,
     FP_MSG_OTA_AVAILABLE},
    {FP_MSG_OTA_AVAILABLE, 4, "ota_available", FP_DIR_S2C, FP_AUTH_CONTROL, 2, false,
     FP_MSG_OTA_STATUS},
    {FP_MSG_OTA_NONE, 5, "ota_none", FP_DIR_S2C, FP_AUTH_NONE, 2, false, FP_MSG_COUNT},
    {FP_MSG_OTA_CANCEL, 6, "ota_cancel", FP_DIR_S2C, FP_AUTH_CONTROL, 2, false,
     FP_MSG_OTA_STATUS},
    {FP_MSG_OTA_STATUS, 7, "ota_status", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_HEARTBEAT, 8, "heartbeat", FP_DIR_C2S, FP_AUTH_NONE, 2, false, FP_MSG_COUNT},
    {FP_MSG_DP_REPORT, 9, "dp_report", FP_DIR_C2S, FP_AUTH_NONE, 2, false, FP_MSG_COUNT},
    {FP_MSG_DP_READ, 10, "dp_read", FP_DIR_S2C, FP_AUTH_NONE, 2, true, FP_MSG_DP_REPORT},
    {FP_MSG_DP_WRITE, 11, "dp_write", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_DP_WRITE_RESULT},
    {FP_MSG_DP_WRITE_RESULT, 12, "dp_write_result", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_COMMAND, 13, "command", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_COMMAND_RESULT},
    {FP_MSG_COMMAND_RESULT, 14, "command_result", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_ERROR_REPORT, 15, "error_report", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_DEVICE_ALERT, 16, "device_alert", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_LOG_READ, 17, "log_read", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_LOG_BATCH},
    {FP_MSG_LOG_BATCH, 18, "log_batch", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_LOG_READ_PREV, 19, "log_read_prev", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_LOG_BATCH},
    {FP_MSG_LOG_ACK_PREV, 20, "log_ack_prev", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_LOG_ACK_RESULT},
    {FP_MSG_LOG_ACK_RESULT, 21, "log_ack_result", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
    {FP_MSG_HISTORY_READ, 22, "history_read", FP_DIR_S2C, FP_AUTH_CONTROL, 2, true,
     FP_MSG_HISTORY_BATCH},
    {FP_MSG_HISTORY_BATCH, 23, "history_batch", FP_DIR_C2S, FP_AUTH_NONE, 2, false,
     FP_MSG_COUNT},
};

/* test_meta — table contents, name lookups in both directions, range guards. */
static void test_meta(void) {
    t_section("meta table");
    CHECK(sizeof META / sizeof META[0] == FP_MSG_COUNT, "expectation covers all types");
    CHECK(FP_MSG_COUNT == 24, "24 message types");
    for (size_t i = 0; i < sizeof META / sizeof META[0]; i++) {
        const meta_exp_t *e = &META[i];
        const fp_msg_meta_t *m = fp_msg_meta(e->t);
        CHECK((int)e->t == e->wire_id, "%s: enum value %d", e->name, e->wire_id);
        CHECK(m != NULL && m->type == e->t, "%s: meta row belongs to the type", e->name);
        if (!m) continue;
        CHECK(strcmp(m->name, e->name) == 0, "%s: name", e->name);
        CHECK(m->dir == e->dir, "%s: direction", e->name);
        CHECK(m->auth == e->auth, "%s: auth class", e->name);
        CHECK(m->wire == e->v, "%s: envelope version", e->name);
        CHECK(m->is_request == e->req, "%s: request flag", e->name);
        CHECK(m->response == e->rsp, "%s: response type", e->name);
        CHECK(strcmp(fp_msg_type_name(e->t), e->name) == 0, "%s: type_name", e->name);
        CHECK(fp_msg_type_from_name(e->name) == e->t, "%s: from_name", e->name);
    }
    /* Everything that changes device state must be MAC-protected. */
    static const fp_msg_type_t ctl[] = {FP_MSG_COMMAND, FP_MSG_DP_WRITE,
                                        FP_MSG_OTA_AVAILABLE, FP_MSG_OTA_CANCEL,
                                        FP_MSG_LOG_ACK_PREV};
    for (size_t i = 0; i < sizeof ctl / sizeof ctl[0]; i++)
        CHECK(fp_msg_meta(ctl[i])->auth == FP_AUTH_CONTROL &&
              fp_msg_meta(ctl[i])->dir == FP_DIR_S2C, "%s is s2c control",
              fp_msg_type_name(ctl[i]));

    CHECK(fp_msg_meta(FP_MSG_COUNT) == NULL, "meta(COUNT) = NULL");
    CHECK(fp_msg_meta((fp_msg_type_t)1000) == NULL, "meta(1000) = NULL");
    CHECK(strcmp(fp_msg_type_name(FP_MSG_COUNT), "?") == 0, "name(COUNT) = ?");
    CHECK(strcmp(fp_msg_type_name((fp_msg_type_t)1000), "?") == 0, "name(1000) = ?");
    CHECK(fp_msg_type_from_name("") == FP_MSG_COUNT, "from_name(\"\")");
    CHECK(fp_msg_type_from_name("?") == FP_MSG_COUNT, "from_name(\"?\")");
    CHECK(fp_msg_type_from_name("HELLO") == FP_MSG_COUNT, "from_name is case-sensitive");
    CHECK(fp_msg_type_from_name("hello_") == FP_MSG_COUNT, "no prefix match (longer)");
    CHECK(fp_msg_type_from_name("hell") == FP_MSG_COUNT, "no prefix match (shorter)");
    CHECK(fp_msg_type_from_name("log_read_prev") == FP_MSG_LOG_READ_PREV &&
          fp_msg_type_from_name("log_read") == FP_MSG_LOG_READ, "names sharing a prefix");
    CHECK(FP_WIRE_VERSION == 2 && FP_HANDSHAKE_VERSION == 1, "protocol versions");
    CHECK(strcmp(FP_AUTH_SCHEME, "hmac-sha256") == 0 &&
          strcmp(FP_AUTH_SCOPE, "control") == 0 &&
          strcmp(FP_SESSION_PROOF_MSG, "ota_check") == 0, "auth constants");
}

/* ---- generic parse/build round trip --------------------------------------- */

typedef bool   (*parse_fn)(const cJSON *root, void *out);
typedef cJSON *(*build_fn)(const void *m);

/* Uniform adapters around the typed fp_<name>_parse / fp_<name>_build pairs. */
#define ADAPT(n)                                                          \
    static bool parse_##n(const cJSON *r, void *out) {                    \
        return fp_##n##_parse(r, (fp_##n##_t *)out);                      \
    }                                                                     \
    static cJSON *build_##n(const void *m) {                              \
        return fp_##n##_build((const fp_##n##_t *)m);                     \
    }
ADAPT(hello) ADAPT(hello_ack) ADAPT(protocol_mismatch) ADAPT(ota_check)
ADAPT(ota_available) ADAPT(ota_none) ADAPT(ota_cancel) ADAPT(ota_status)
ADAPT(heartbeat) ADAPT(dp_report) ADAPT(dp_read) ADAPT(dp_write)
ADAPT(dp_write_result) ADAPT(command) ADAPT(command_result) ADAPT(error_report)
ADAPT(device_alert)

/* One message under test. `keys` lists every body member as "name:kind" with
 * kind s(tring) n(umber) b(ool) a(ny container); a trailing '!' marks a member
 * the parser requires. `sample` is a body that uses every member. */
typedef struct {
    const char *name;
    parse_fn    parse;
    build_fn    build;
    const char *keys;
    const char *sample;
} msg_case_t;

#define CASE(n, keys, sample) {#n, parse_##n, build_##n, keys, sample}

static const msg_case_t CASES[] = {
    CASE(hello,
         "device_id:s! protocol_version:n! fw_version:s! hw_rev:s boot_reason:s "
         "auth_schemes:a auth_kids:a client_nonce:s",
         "{\"device_id\":\"esp32-a1b2c3d4e5f6\",\"protocol_version\":2,"
         "\"fw_version\":\"4.44.0\",\"hw_rev\":\"rev-c\",\"boot_reason\":\"power_on\","
         "\"auth_schemes\":[\"hmac-sha256\"],\"auth_kids\":[\"1\",\"2\"],"
         "\"client_nonce\":\"Yt8m1Q5fT3oQh2bJ0a9w7w==\"}"),
    CASE(hello_ack,
         "accepted:b! supported_protocols:a! server_ts:n! reason:s auth_required:b "
         "auth_scheme:s auth_scope:s auth_kid:s server_nonce:s",
         "{\"accepted\":true,\"supported_protocols\":[1,2],\"server_ts\":1718370040000,"
         "\"reason\":\"ok\",\"auth_required\":true,\"auth_scheme\":\"hmac-sha256\","
         "\"auth_scope\":\"control\",\"auth_kid\":\"1\","
         "\"server_nonce\":\"9f3aK2pL0xQ7sV4nB1dC8g==\"}"),
    CASE(protocol_mismatch, "device_protocols:a! server_protocols:a! reason:s!",
         "{\"device_protocols\":[2],\"server_protocols\":[3,4],\"reason\":\"no_common\"}"),
    CASE(ota_check, "current_version:s! hw_rev:s",
         "{\"current_version\":\"4.44.0\",\"hw_rev\":\"rev-c\"}"),
    CASE(ota_available,
         "target_version:s! url:s! size:n! crc32:n! sha256:s! mandatory:b! "
         "max_attempts:n",
         "{\"target_version\":\"4.45.0\",\"url\":\"https://ota.example/fw.bin\","
         "\"size\":1500000,\"crc32\":4294967295,\"sha256\":\"ab12\",\"mandatory\":false,"
         "\"max_attempts\":3}"),
    CASE(ota_none, "", "{}"),
    CASE(ota_cancel, "reason:s", "{\"reason\":\"superseded\"}"),
    CASE(ota_status,
         "target_version:s! state:s! attempt:n progress_pct:n error:s error_detail:s",
         "{\"target_version\":\"4.45.0\",\"state\":\"failed\",\"attempt\":2,"
         "\"progress_pct\":57,\"error\":\"link_poor\",\"error_detail\":\"rssi\"}"),
    CASE(heartbeat, "uptime_s:n! fw_version:s! fault_active:b",
         "{\"uptime_s\":4000000000,\"fw_version\":\"4.44.0\",\"fault_active\":true}"),
    CASE(dp_report, "seq:n! dp:a! unknown:a",
         "{\"seq\":4294967295,\"dp\":{\"Fon_Current_Pressure\":3.25,\"S\":\"x\"},"
         "\"unknown\":[\"Nope\"]}"),
    CASE(dp_read, "names:a!", "{\"names\":[\"Fon_Current_Pressure\",\"Fon_Mode\"]}"),
    CASE(dp_write, "dp:a!", "{\"dp\":{\"Fon_Mode\":2,\"Fon_Limit\":1.5}}"),
    CASE(dp_write_result, "status:s! errors:a readback:a",
         "{\"status\":\"rejected\",\"errors\":{\"Fon_Mode\":\"range\"},"
         "\"readback\":{\"Fon_Mode\":1}}"),
    CASE(command, "command:s! target_state:s duration_steps:n",
         "{\"command\":\"turn_on_duration\",\"target_state\":\"On\","
         "\"duration_steps\":65535}"),
    CASE(command_result,
         "command:s! status:s! error:s error_detail:s retry_after_s:n readback:a",
         "{\"command\":\"set_state\",\"status\":\"deferred\",\"error\":\"busy\","
         "\"error_detail\":\"ota\",\"retry_after_s\":30,\"readback\":{\"State\":3}}"),
    CASE(error_report, "status:s! active_faults:a log:a",
         "{\"status\":\"fault\",\"active_faults\":[{\"code\":\"dry_run\"}],"
         "\"log\":[{\"t\":1,\"code\":\"x\"},{\"t\":2,\"code\":\"y\"}]}"),
    CASE(device_alert,
         "code:s! severity:s! datapoint:s value:n threshold:n detail:s",
         "{\"code\":\"dry_run\",\"severity\":\"fault\","
         "\"datapoint\":\"Fon_Current_Pressure\",\"value\":0.5,\"threshold\":2.25,"
         "\"detail\":\"no water\"}"),
};
#define N_CASES (sizeof CASES / sizeof CASES[0])

/* Scratch big enough (and suitably aligned) for the largest message struct. */
typedef union { long double align; unsigned char raw[512]; } msg_buf_t;

/* wrong_typed — a value whose JSON type is wrong for member kind k. */
static cJSON *wrong_typed(char k) {
    switch (k) {
        case 's': return cJSON_CreateNumber(7);
        case 'n': return cJSON_CreateString("7");
        default:  return cJSON_CreateString("true");   /* 'b' */
    }
}

/* run_case — the generic checks for one message. */
static void run_case(const msg_case_t *c) {
    msg_buf_t buf;
    cJSON *full = cJSON_Parse(c->sample);
    CHECK(full != NULL, "%s: sample is valid JSON", c->name);
    if (!full) return;

    /* Full round trip: parse -> build reproduces the sample exactly. */
    CHECK(c->parse(full, &buf), "%s: full sample parses", c->name);
    cJSON *again = c->build(&buf);
    CHECK(again && cJSON_Compare(full, again, true), "%s: parse->build == sample", c->name);
    /* ...and survives the wire: print -> parse -> parse -> build. */
    char *txt = again ? cJSON_PrintUnformatted(again) : NULL;
    cJSON *wire = txt ? cJSON_Parse(txt) : NULL;
    msg_buf_t buf2;
    CHECK(wire && c->parse(wire, &buf2), "%s: wire text parses", c->name);
    cJSON *third = wire ? c->build(&buf2) : NULL;
    CHECK(third && cJSON_Compare(full, third, true), "%s: second generation equal", c->name);
    cJSON_Delete(third);
    cJSON_Delete(wire);
    free(txt);
    cJSON_Delete(again);

    /* Unknown extra members are ignored (forward compatibility). */
    cJSON *extra = cJSON_Duplicate(full, 1);
    cJSON_AddStringToObject(extra, "zz_future_member", "x");
    CHECK(c->parse(extra, &buf), "%s: unknown member tolerated", c->name);
    again = c->build(&buf);
    CHECK(again && cJSON_Compare(full, again, true), "%s: unknown member not copied",
          c->name);
    cJSON_Delete(again);
    cJSON_Delete(extra);

    int n_required = 0;
    char keys[256];
    snprintf(keys, sizeof keys, "%s", c->keys);
    for (char *tok = strtok(keys, " "); tok; tok = strtok(NULL, " ")) {
        char *colon = strchr(tok, ':');
        *colon = '\0';
        char kind = colon[1];
        bool required = colon[2] == '!';
        n_required += required;

        /* Member removed. */
        cJSON *m = cJSON_Duplicate(full, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(m, tok);
        bool ok = c->parse(m, &buf);
        if (required) {
            CHECK(!ok, "%s: missing required \"%s\" rejected", c->name, tok);
        } else {
            CHECK(ok, "%s: optional \"%s\" may be absent", c->name, tok);
            again = c->build(&buf);
            CHECK(again && cJSON_Compare(m, again, true),
                  "%s: build omits absent \"%s\"", c->name, tok);
            cJSON_Delete(again);
        }
        cJSON_Delete(m);

        /* Member present with the wrong JSON type (scalars only: container
         * members are handed through as-is for the application to inspect). */
        if (kind != 'a') {
            m = cJSON_Duplicate(full, 1);
            cJSON *reduced = cJSON_Duplicate(full, 1);
            cJSON_DeleteItemFromObjectCaseSensitive(reduced, tok);
            cJSON_ReplaceItemInObjectCaseSensitive(m, tok, wrong_typed(kind));
            ok = c->parse(m, &buf);
            if (required) {
                CHECK(!ok, "%s: wrongly typed required \"%s\" rejected", c->name, tok);
            } else {
                CHECK(ok, "%s: wrongly typed optional \"%s\" tolerated", c->name, tok);
                again = c->build(&buf);
                CHECK(again && cJSON_Compare(reduced, again, true),
                      "%s: wrongly typed \"%s\" is dropped, not copied", c->name, tok);
                cJSON_Delete(again);
            }
            /* JSON null is never an acceptable scalar. */
            cJSON_ReplaceItemInObjectCaseSensitive(m, tok, cJSON_CreateNull());
            ok = c->parse(m, &buf);
            CHECK(ok == !required, "%s: null \"%s\" -> %s", c->name, tok,
                  required ? "rejected" : "treated as absent");
            cJSON_Delete(reduced);
            cJSON_Delete(m);
        }

        /* Member spelled in another case is a different member. */
        if (required) {
            m = cJSON_Duplicate(full, 1);
            cJSON *it = cJSON_DetachItemFromObjectCaseSensitive(m, tok);
            char up[64];
            snprintf(up, sizeof up, "%s", tok);
            up[0] = (char)(up[0] - 'a' + 'A');
            cJSON_AddItemToObject(m, up, it);
            CHECK(!c->parse(m, &buf), "%s: \"%s\" does not satisfy \"%s\"", c->name, up,
                  tok);
            cJSON_Delete(m);
        }
    }

    /* Empty object and non-object roots. */
    cJSON *empty = cJSON_CreateObject();
    CHECK(c->parse(empty, &buf) == (n_required == 0), "%s: {} %s", c->name,
          n_required ? "rejected" : "accepted");
    cJSON_Delete(empty);
    cJSON *arr = cJSON_Parse("[1,2,3]");
    CHECK(c->parse(arr, &buf) == (n_required == 0), "%s: array root", c->name);
    cJSON_Delete(arr);
    CHECK(c->parse(NULL, &buf) == (n_required == 0), "%s: NULL root", c->name);

    /* An all-zero struct (nothing set) builds without crashing; required string
     * members that are NULL are simply left out. */
    memset(&buf, 0, sizeof buf);
    cJSON *z = c->build(&buf);
    CHECK(z != NULL && cJSON_IsObject(z), "%s: zeroed struct builds an object", c->name);
    char *zt = z ? cJSON_PrintUnformatted(z) : NULL;
    CHECK(zt != NULL, "%s: zeroed struct prints", c->name);
    free(zt);
    cJSON_Delete(z);
    cJSON_Delete(full);
}

/* ---- typed spot checks ----------------------------------------------------- */

/* test_typed_fields — values land in the right struct members with the right
 * C types (the generic round trip cannot see a swapped pair of members). */
static void test_typed_fields(void) {
    t_section("typed struct members");
    cJSON *r;

    r = cJSON_Parse(CASES[0].sample);
    fp_hello_t h;
    CHECK(fp_hello_parse(r, &h), "hello parses");
    CHECK(strcmp(h.device_id, "esp32-a1b2c3d4e5f6") == 0 && h.protocol_version == 2 &&
          strcmp(h.fw_version, "4.44.0") == 0 && strcmp(h.hw_rev, "rev-c") == 0 &&
          strcmp(h.boot_reason, "power_on") == 0, "hello scalars");
    CHECK(cJSON_IsArray(h.auth_schemes) && cJSON_GetArraySize(h.auth_kids) == 2 &&
          strcmp(h.client_nonce, "Yt8m1Q5fT3oQh2bJ0a9w7w==") == 0, "hello arrays/nonce");
    CHECK(h.has_device_id && h.has_protocol_version && h.has_fw_version && h.has_hw_rev &&
          h.has_boot_reason && h.has_auth_schemes && h.has_auth_kids &&
          h.has_client_nonce, "hello has_ flags");
    CHECK(h.auth_kids == cJSON_GetObjectItem(r, "auth_kids"), "containers are borrowed");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[1].sample);
    fp_hello_ack_t a;
    CHECK(fp_hello_ack_parse(r, &a), "hello_ack parses");
    CHECK(a.accepted && a.server_ts == 1718370040000LL && a.auth_required &&
          strcmp(a.reason, "ok") == 0 && strcmp(a.auth_scheme, "hmac-sha256") == 0 &&
          strcmp(a.auth_scope, "control") == 0 && strcmp(a.auth_kid, "1") == 0 &&
          strcmp(a.server_nonce, "9f3aK2pL0xQ7sV4nB1dC8g==") == 0, "hello_ack members");
    cJSON_Delete(r);
    r = cJSON_Parse("{\"accepted\":false,\"supported_protocols\":[],\"server_ts\":0}");
    CHECK(fp_hello_ack_parse(r, &a) && !a.accepted && a.has_accepted && !a.has_reason &&
          !a.has_auth_kid && !a.has_server_nonce && a.reason == NULL,
          "hello_ack minimal: accepted=false, optionals unset");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[4].sample);
    fp_ota_available_t oa;
    CHECK(fp_ota_available_parse(r, &oa), "ota_available parses");
    CHECK(strcmp(oa.target_version, "4.45.0") == 0 &&
          strcmp(oa.url, "https://ota.example/fw.bin") == 0 && oa.size == 1500000u &&
          oa.crc32 == 0xffffffffu && strcmp(oa.sha256, "ab12") == 0 && !oa.mandatory &&
          oa.has_mandatory && oa.max_attempts == 3, "ota_available members");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[7].sample);
    fp_ota_status_t os;
    CHECK(fp_ota_status_parse(r, &os) && strcmp(os.state, "failed") == 0 &&
          os.attempt == 2 && os.progress_pct == 57 && strcmp(os.error, "link_poor") == 0 &&
          strcmp(os.error_detail, "rssi") == 0, "ota_status members");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[8].sample);
    fp_heartbeat_t hb;
    CHECK(fp_heartbeat_parse(r, &hb) && hb.uptime_s == 4000000000u && hb.fault_active &&
          strcmp(hb.fw_version, "4.44.0") == 0, "heartbeat members (u32 uptime)");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[9].sample);
    fp_dp_report_t dr;
    CHECK(fp_dp_report_parse(r, &dr) && dr.seq == 0xffffffffu && cJSON_IsObject(dr.dp) &&
          cJSON_IsArray(dr.unknown), "dp_report members");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[13].sample);
    fp_command_t cm;
    CHECK(fp_command_parse(r, &cm) && strcmp(cm.command, "turn_on_duration") == 0 &&
          strcmp(cm.target_state, "On") == 0 && cm.duration_steps == 65535,
          "command members");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[14].sample);
    fp_command_result_t cr;
    CHECK(fp_command_result_parse(r, &cr) && strcmp(cr.command, "set_state") == 0 &&
          strcmp(cr.status, "deferred") == 0 && strcmp(cr.error, "busy") == 0 &&
          strcmp(cr.error_detail, "ota") == 0 && cr.retry_after_s == 30 &&
          cJSON_IsObject(cr.readback), "command_result members");
    cJSON_Delete(r);

    r = cJSON_Parse(CASES[16].sample);
    fp_device_alert_t da;
    CHECK(fp_device_alert_parse(r, &da) && strcmp(da.code, "dry_run") == 0 &&
          strcmp(da.severity, "fault") == 0 && da.value == 0.5f && da.threshold == 2.25f &&
          strcmp(da.datapoint, "Fon_Current_Pressure") == 0 &&
          strcmp(da.detail, "no water") == 0, "device_alert members");
    cJSON_Delete(r);

    /* Builders: the has_ flag (or a non-NULL container) decides about optional
     * members; builders duplicate containers, the caller keeps ownership. */
    fp_ota_status_t st = {0};
    st.target_version = "1.2.3"; st.state = "downloading";
    cJSON *o = fp_ota_status_build(&st);
    CHECK(o && cJSON_GetArraySize(o) == 2, "ota_status: only required members");
    cJSON_Delete(o);
    st.progress_pct = 0; st.has_progress_pct = true;
    st.attempt = 255;    st.has_attempt = true;
    o = fp_ota_status_build(&st);
    CHECK(o && t_has(o, "progress_pct") && t_num(o, "progress_pct", -1) == 0 &&
          t_num(o, "attempt", -1) == 255, "ota_status: zero is emitted when has_ set");
    cJSON_Delete(o);

    cJSON *dp = cJSON_CreateObject();
    cJSON_AddNumberToObject(dp, "P", 1.5);
    fp_dp_report_t rep = {0};
    rep.seq = 7; rep.has_seq = true; rep.dp = dp; rep.has_dp = true;
    o = fp_dp_report_build(&rep);
    cJSON *odp = cJSON_GetObjectItemCaseSensitive(o, "dp");
    CHECK(odp && odp != dp && t_num(odp, "P", 0) == 1.5, "dp_report: dp is duplicated");
    cJSON_Delete(o);
    CHECK(t_num(dp, "P", 0) == 1.5, "dp_report: caller's object stays valid");
    cJSON_Delete(dp);

    fp_device_alert_t al = {0};
    al.code = "x"; al.severity = "warning";
    o = fp_device_alert_build(&al);
    CHECK(o && cJSON_GetArraySize(o) == 2 && !t_has(o, "value") && !t_has(o, "threshold"),
          "device_alert: no datapoint -> no value/threshold");
    cJSON_Delete(o);

    fp_hello_t hh = {0};
    hh.device_id = "d"; hh.protocol_version = 255; hh.fw_version = "f";
    o = fp_hello_build(&hh);
    CHECK(o && cJSON_GetArraySize(o) == 3 && t_num(o, "protocol_version", 0) == 255,
          "hello: minimal body, u8 max");
    cJSON_Delete(o);
}

int main(void) {
    test_meta();
    t_section("parse/build round trips and rejects (17 message bodies)");
    for (size_t i = 0; i < N_CASES; i++) run_case(&CASES[i]);
    test_typed_fields();
    return t_done("MSGS TEST");
}
