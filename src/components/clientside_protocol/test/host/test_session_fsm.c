// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host test of the session state machine beyond the happy path of
 * test_session.c: message ordering, unknown/misdirected types, malformed and
 * oversized frames, every request handler with its auth/reject/reply rules,
 * the replay window, reconnect and close. The test plays the server: frames
 * are signed with the session's nonces exactly like the peer would do.
 * Build: run_host_tests.sh. */
#include "fp_session.h"
#include "fp_auth.h"
#include "fountain_msgs.h"
#include "fountain_proto.h"

#include "test_common.h"

int64_t fp_now_ms(void) { return 1718370040000LL; }   /* fixed clock for the test */

/* ---- recording transport + application stubs ------------------------------ */

#define CAPSZ (256 * 1024)
static char g_last[CAPSZ];    /* last frame handed to the transport            */
static int  g_sent;           /* frames handed to the transport                */
static bool g_send_ok = true; /* what the transport reports back               */

/* cap_send — transport stub: keep the last frame, count, report g_send_ok. */
static bool cap_send(void *ctx, const char *json) {
    (void)ctx;
    snprintf(g_last, sizeof g_last, "%s", json);
    g_sent++;
    return g_send_ok;
}

/* What the application callbacks saw. */
static struct {
    int  snap_calls, snap_names;      /* fill_snapshot: calls, size of names (-1 NULL) */
    int  cmd_calls;   char cmd_name[32];
    int  wr_calls;    bool wr_dp_null; double wr_value;
    int  ready_calls;
    int  ota_calls;   char ota_url[64];
    int  log_calls;   uint32_t log_since; uint8_t log_level; uint16_t log_max;
    bool log_prev;
    int  hist_calls;  uint32_t hist_since, hist_max;
    int  ack_calls;   uint32_t ack_boot; bool ack_result;
    int  chg_calls;   int chg_count;
    bool cmd_sets_command;
    void *user_seen;
} app;

static int g_user_tag;   /* its address is cfg.user; callbacks must receive it */

/* cb_snap — fill_snapshot stub: record the names argument, add two points. */
static void cb_snap(cJSON *dp, const cJSON *names, void *u) {
    app.snap_calls++;
    app.snap_names = names ? cJSON_GetArraySize(names) : -1;
    app.user_seen = u;
    cJSON_AddNumberToObject(dp, "Fon_Current_Pressure", 3.25);
    cJSON_AddNumberToObject(dp, "Fon_Current_State", 3);
}
/* cb_cmd — on_command stub: record the command name, answer "applied". */
static void cb_cmd(const cJSON *m, cJSON *res, void *u) {
    app.cmd_calls++;
    app.user_seen = u;
    snprintf(app.cmd_name, sizeof app.cmd_name, "%s", t_str(m, "command"));
    cJSON_AddStringToObject(res, "status", "applied");
    if (app.cmd_sets_command) cJSON_AddStringToObject(res, "command", "from_app");
}
/* cb_wr — on_dp_write stub: record the dp object, answer "applied". */
static void cb_wr(const cJSON *dp, cJSON *res, void *u) {
    app.wr_calls++;
    app.user_seen = u;
    app.wr_dp_null = (dp == NULL);
    app.wr_value = t_num(dp, "Fon_Mode", -1);
    cJSON_AddStringToObject(res, "status", "applied");
}
/* cb_ready — on_ready stub. */
static void cb_ready(void *u) { app.ready_calls++; app.user_seen = u; }
/* cb_ota — on_ota stub: copy the url out of the verified message. */
static void cb_ota(const cJSON *m, void *u) {
    app.ota_calls++;
    app.user_seen = u;
    snprintf(app.ota_url, sizeof app.ota_url, "%s", t_str(m, "url"));
}
/* cb_log — fill_log_batch stub: record the request parameters. */
static void cb_log(cJSON *body, uint32_t since, uint8_t lvl, uint16_t max, bool prev,
                   void *u) {
    app.log_calls++;
    app.user_seen = u;
    app.log_since = since; app.log_level = lvl; app.log_max = max; app.log_prev = prev;
    cJSON_AddNumberToObject(body, "boot_id", 77);
    cJSON_AddItemToObject(body, "records", cJSON_CreateArray());
}
/* cb_hist — fill_history_batch stub. */
static void cb_hist(cJSON *body, uint32_t since, uint32_t max, void *u) {
    app.hist_calls++;
    app.user_seen = u;
    app.hist_since = since; app.hist_max = max;
    cJSON_AddItemToObject(body, "samples", cJSON_CreateArray());
    cJSON_AddNumberToObject(body, "next_seq", 9);
}
/* cb_ack — on_log_ack_prev stub. */
static bool cb_ack(uint32_t boot_id, void *u) {
    app.ack_calls++;
    app.user_seen = u;
    app.ack_boot = boot_id;
    return app.ack_result;
}
/* cb_chg — fill_changes stub: report app.chg_count changed points. */
static int cb_chg(cJSON *dp, void *u) {
    app.chg_calls++;
    app.user_seen = u;
    for (int i = 0; i < app.chg_count; i++) cJSON_AddNumberToObject(dp, "Chg", i);
    return app.chg_count;
}

/* full_cfg — configuration with every callback bound. */
static fp_config_t full_cfg(void) {
    fp_config_t c = {0};
    c.device_id = T_DID; c.serial = T_SERIAL;
    c.auth_kid = "1"; c.auth_key = T_KEY; c.auth_key_len = sizeof T_KEY;
    c.fw_version = "4.44.0"; c.hw_rev = "rev-c";
    c.fill_snapshot = cb_snap; c.on_command = cb_cmd; c.on_dp_write = cb_wr;
    c.on_ready = cb_ready; c.on_ota = cb_ota; c.fill_log_batch = cb_log;
    c.fill_history_batch = cb_hist; c.on_log_ack_prev = cb_ack;
    c.fill_changes = cb_chg;
    c.user = &g_user_tag;
    return c;
}

/* ---- server-side helpers ---------------------------------------------------- */

/* reset_rec — forget what transport and application recorded so far. */
static void reset_rec(void) {
    g_last[0] = '\0';
    g_sent = 0;
    g_send_ok = true;
    memset(&app, 0, sizeof app);
}

/* last — the last sent frame parsed (caller deletes); NULL when nothing sent. */
static cJSON *last(void) { return g_last[0] ? cJSON_Parse(g_last) : NULL; }

/* last_is — last sent frame has the given type. */
static bool last_is(const char *type) {
    cJSON *m = last();
    bool ok = m && strcmp(t_str(m, "type"), type) == 0;
    cJSON_Delete(m);
    return ok;
}

/* last_str_is — string member k of the last sent frame equals v. */
static bool last_str_is(const char *k, const char *v) {
    cJSON *m = last();
    bool ok = m && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(m, k)) &&
              strcmp(t_str(m, k), v) == 0;
    cJSON_Delete(m);
    return ok;
}

#define ACK_FMT                                                              \
    "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"in_reply_to\":\"hello-1\","  \
    "\"accepted\":true,\"supported_protocols\":[1,2],\"server_ts\":1,"       \
    "\"auth_required\":true,\"auth_scheme\":\"hmac-sha256\","                \
    "\"auth_scope\":\"control\",\"auth_kid\":\"%s\",\"server_nonce\":\"%s\"}"
#define OTA_NONE "{\"v\":2,\"type\":\"ota_none\",\"ts\":1,\"in_reply_to\":\"chk-1\"}"

/* srv_ack — deliver an accepting hello_ack with the given kid / server nonce. */
static bool srv_ack(fp_session_t *s, const char *kid, const char *snonce) {
    char ack[1024];
    snprintf(ack, sizeof ack, ACK_FMT, kid, snonce);
    return fp_session_message_handle(s, ack);
}

/* srv_signed — sign a JSON text as the server of session s (kid "1", the
 * session's nonces) with sequence number seq. Caller frees. */
static char *srv_signed(const fp_session_t *s, const char *json, long seq) {
    cJSON *m = cJSON_Parse(json);
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", seq, "s2c", T_DID, s->server_nonce,
                         s->client_nonce);
    char *txt = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    return txt;
}

/* srv_send — sign and deliver in one step; returns the handler's result. */
static bool srv_send(fp_session_t *s, const char *json, long seq) {
    char *txt = srv_signed(s, json, seq);
    bool r = fp_session_message_handle(s, txt);
    free(txt);
    return r;
}

/* connect_only — fresh connection: init, reset, hello (not yet negotiated). */
static void connect_only(fp_session_t *s, const fp_config_t *cfg) {
    fp_session_init(s, cfg, cap_send, NULL);
    fp_session_reset(s);
    fp_session_hello_send(s);
}

/* bring_up — connection up to RUNNING (hello, hello_ack, ota_none); the
 * recorders are cleared afterwards so a test sees only its own traffic. */
static void bring_up(fp_session_t *s, const fp_config_t *cfg) {
    connect_only(s, cfg);
    srv_ack(s, "1", T_SNONCE);
    fp_session_message_handle(s, OTA_NONE);
    reset_rec();
}

#define CMD(id)   "{\"v\":2,\"type\":\"command\",\"ts\":5,\"msg_id\":\"" id "\"," \
                  "\"command\":\"set_state\",\"target_state\":\"Auto\"}"
#define WRITE(id) "{\"v\":2,\"type\":\"dp_write\",\"ts\":5,\"msg_id\":\"" id "\"," \
                  "\"dp\":{\"Fon_Mode\":2}}"

/* ---- tests -------------------------------------------------------------------- */

/* test_lifecycle — init/reset state and the hello frame. */
static void test_lifecycle(void) {
    t_section("init / hello");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    memset(&s, 0xA5, sizeof s);
    fp_session_init(&s, &cfg, cap_send, &g_user_tag);
    CHECK(s.cfg == &cfg && s.send == cap_send && s.send_ctx == &g_user_tag, "binding");
    CHECK(!s.negotiated && !s.running && s.c2s_seq == 0 && s.report_seq == 0 &&
          s.replay_s2c.last == 0 && s.server_nonce[0] == 0 && s.client_nonce[0] == 0 &&
          s.kid[0] == 0, "init zeroes the runtime state");
    CHECK(!fp_session_running(&s) && !fp_session_negotiated(&s), "state probes");

    reset_rec();
    CHECK(fp_session_hello_send(&s), "hello handed to the transport");
    cJSON *h = last();
    CHECK(g_sent == 1 && h && strcmp(t_str(h, "type"), "hello") == 0, "one hello frame");
    CHECK(t_num(h, "v", 0) == 1, "hello uses handshake envelope v=1");
    CHECK(strcmp(t_str(h, "msg_id"), "hello-1") == 0, "msg_id hello-1");
    CHECK(strcmp(t_str(h, "serial"), T_SERIAL) == 0, "serial");
    CHECK(t_num(h, "ts", 0) == 1718370040000.0, "ts from fp_now_ms");
    CHECK(strcmp(t_str(h, "device_id"), T_DID) == 0, "device_id");
    CHECK(t_num(h, "protocol_version", 0) == FP_WIRE_VERSION, "protocol_version");
    CHECK(strcmp(t_str(h, "fw_version"), "4.44.0") == 0, "fw_version");
    CHECK(strcmp(t_str(h, "hw_rev"), "rev-c") == 0, "hw_rev");
    CHECK(strcmp(t_str(h, "boot_reason"), "power_on") == 0, "boot_reason");
    const cJSON *sch = cJSON_GetObjectItemCaseSensitive(h, "auth_schemes");
    const cJSON *kids = cJSON_GetObjectItemCaseSensitive(h, "auth_kids");
    CHECK(cJSON_GetArraySize(sch) == 1 &&
          strcmp(cJSON_GetArrayItem(sch, 0)->valuestring, "hmac-sha256") == 0, "schemes");
    CHECK(cJSON_GetArraySize(kids) == 1 &&
          strcmp(cJSON_GetArrayItem(kids, 0)->valuestring, "1") == 0, "kids");
    CHECK(strlen(s.client_nonce) == 24 &&
          strcmp(t_str(h, "client_nonce"), s.client_nonce) == 0,
          "client nonce: 16 bytes base64, same as stored");
    CHECK(!t_has(h, "auth") && !t_has(h, "in_reply_to"), "hello is unsigned");
    cJSON_Delete(h);
    CHECK(!s.negotiated && !s.running, "hello alone negotiates nothing");

    char n1[32];
    snprintf(n1, sizeof n1, "%s", s.client_nonce);
    fp_session_hello_send(&s);
    CHECK(strcmp(n1, s.client_nonce) != 0, "every hello draws a fresh nonce");

    cfg.hw_rev = NULL;
    fp_session_hello_send(&s);
    h = last();
    CHECK(h && !t_has(h, "hw_rev"), "no hw_rev configured -> member omitted");
    cJSON_Delete(h);

    g_send_ok = false;
    CHECK(!fp_session_hello_send(&s), "transport refusal is reported");
    g_send_ok = true;
}

/* test_hello_ack — negotiation rules and the signed session proof. */
static void test_hello_ack(void) {
    t_section("hello_ack / ota_check");
    fp_config_t cfg = full_cfg();
    fp_session_t s;

    static const char *bad_acks[] = {
        /* refused */
        "{\"type\":\"hello_ack\",\"accepted\":false,\"reason\":\"unknown_device\","
        "\"auth_kid\":\"1\",\"server_nonce\":\"n\"}",
        /* refused, no reason */
        "{\"type\":\"hello_ack\",\"accepted\":false}",
        /* accepted missing */
        "{\"type\":\"hello_ack\",\"auth_kid\":\"1\",\"server_nonce\":\"n\"}",
        /* accepted not a JSON true */
        "{\"type\":\"hello_ack\",\"accepted\":\"true\",\"auth_kid\":\"1\","
        "\"server_nonce\":\"n\"}",
        "{\"type\":\"hello_ack\",\"accepted\":1,\"auth_kid\":\"1\",\"server_nonce\":\"n\"}",
        /* nonce / kid missing or not strings */
        "{\"type\":\"hello_ack\",\"accepted\":true,\"auth_kid\":\"1\"}",
        "{\"type\":\"hello_ack\",\"accepted\":true,\"server_nonce\":\"n\"}",
        "{\"type\":\"hello_ack\",\"accepted\":true,\"auth_kid\":1,\"server_nonce\":\"n\"}",
        "{\"type\":\"hello_ack\",\"accepted\":true,\"auth_kid\":\"1\",\"server_nonce\":5}",
        "{\"type\":\"hello_ack\",\"accepted\":true,\"auth_kid\":null,"
        "\"server_nonce\":null}",
    };
    for (size_t i = 0; i < sizeof bad_acks / sizeof bad_acks[0]; i++) {
        connect_only(&s, &cfg);
        reset_rec();
        CHECK(fp_session_message_handle(&s, bad_acks[i]), "bad ack %zu is valid JSON", i);
        CHECK(!s.negotiated && !s.running && g_sent == 0 && s.c2s_seq == 0 &&
              s.server_nonce[0] == 0 && s.kid[0] == 0,
              "bad ack %zu: nothing negotiated, nothing sent", i);
    }

    connect_only(&s, &cfg);
    reset_rec();
    CHECK(srv_ack(&s, "1", T_SNONCE), "good ack handled");
    CHECK(s.negotiated && !s.running, "negotiated, not yet running");
    CHECK(strcmp(s.server_nonce, T_SNONCE) == 0 && strcmp(s.kid, "1") == 0,
          "nonce and kid stored");
    CHECK(app.ready_calls == 0, "on_ready not before ota_none");
    cJSON *oc = last();
    CHECK(g_sent == 1 && oc && strcmp(t_str(oc, "type"), "ota_check") == 0,
          "ota_check follows immediately");
    CHECK(t_num(oc, "v", 0) == 2 && strcmp(t_str(oc, "msg_id"), "chk-1") == 0,
          "ota_check envelope");
    CHECK(strcmp(t_str(oc, "current_version"), "4.44.0") == 0 &&
          strcmp(t_str(oc, "hw_rev"), "rev-c") == 0, "ota_check body");
    const cJSON *au = cJSON_GetObjectItemCaseSensitive(oc, "auth");
    CHECK(cJSON_IsObject(au) && t_num(au, "seq", 0) == 1 && s.c2s_seq == 1,
          "session proof carries c2s seq 1");
    const char *reason = "-";
    CHECK(fp_auth_message_verify(oc, T_KEY, sizeof T_KEY, "1", "c2s", T_DID, T_SNONCE,
                                 s.client_nonce, &reason) == 1,
          "server can verify the proof (%s)", reason);
    CHECK(!fp_auth_message_verify(oc, T_KEY, sizeof T_KEY, "1", "c2s", T_DID,
                                  "other-nonce", s.client_nonce, &reason),
          "proof is bound to this server nonce");
    cJSON_Delete(oc);

    /* Oversized nonce/kid from the peer must stay inside the session buffers. */
    connect_only(&s, &cfg);
    char cn[32];
    snprintf(cn, sizeof cn, "%s", s.client_nonce);
    char longn[301], longk[101];
    memset(longn, 'N', 300); longn[300] = '\0';
    memset(longk, 'K', 100); longk[100] = '\0';
    srv_ack(&s, longk, longn);
    CHECK(strlen(s.server_nonce) == sizeof s.server_nonce - 1, "nonce cut to buffer");
    CHECK(strlen(s.kid) == sizeof s.kid - 1, "kid cut to buffer");
    CHECK(strcmp(s.client_nonce, cn) == 0, "neighbouring client nonce untouched");
    CHECK(s.cfg == &cfg && s.send == cap_send, "binding untouched");

    /* A repeated hello_ack must not reopen the replay window. */
    bring_up(&s, &cfg);
    srv_send(&s, CMD("c1"), 5);
    CHECK(last_str_is("status", "applied"), "seq 5 accepted");
    srv_ack(&s, "1", T_SNONCE);
    CHECK(s.negotiated, "still negotiated after a second hello_ack");
    reset_rec();
    srv_send(&s, CMD("c2"), 5);
    CHECK(last_str_is("status", "rejected") && app.cmd_calls == 0,
          "seq 5 stays used after a repeated hello_ack");
}

/* test_ordering — what is served in which state. */
static void test_ordering(void) {
    t_section("message ordering");
    fp_config_t cfg = full_cfg();
    fp_session_t s;

    /* Before hello_ack: no control traffic, no periodic traffic. */
    connect_only(&s, &cfg);
    reset_rec();
    CHECK(!fp_session_heartbeat_send(&s, 1) && g_sent == 0, "no heartbeat before running");
    static const char *ctl[] = {
        CMD("x"), WRITE("x"),
        "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"x\"}",
        "{\"v\":2,\"type\":\"log_read_prev\",\"ts\":5,\"msg_id\":\"x\"}",
        "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,\"msg_id\":\"x\",\"boot_id\":1}",
        "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"msg_id\":\"x\"}",
    };
    for (size_t i = 0; i < sizeof ctl / sizeof ctl[0]; i++) {
        CHECK(fp_session_message_handle(&s, ctl[i]), "unsigned control %zu parsed", i);
        CHECK(srv_send(&s, ctl[i], (long)i + 1), "signed control %zu parsed", i);
    }
    CHECK(g_sent == 0, "control before hello_ack: no reply at all");
    CHECK(app.cmd_calls + app.wr_calls + app.log_calls + app.hist_calls + app.ack_calls
          == 0, "control before hello_ack: no callback");
    CHECK(s.replay_s2c.last == 0, "ignored frames do not consume sequence numbers");

    /* dp_read is read-only and served in every state. */
    CHECK(fp_session_message_handle(&s, "{\"v\":2,\"type\":\"dp_read\",\"ts\":1,"
                                        "\"msg_id\":\"r0\",\"names\":[]}"),
          "dp_read before hello_ack");
    CHECK(g_sent == 1 && last_is("dp_report") && last_str_is("in_reply_to", "r0"),
          "dp_read answered before negotiation");

    /* Negotiated but not running: still no control. */
    srv_ack(&s, "1", T_SNONCE);
    reset_rec();
    char *early = srv_signed(&s, CMD("early"), 1);
    fp_session_message_handle(&s, early);
    srv_send(&s, WRITE("early"), 2);
    CHECK(g_sent == 0 && app.cmd_calls == 0 && app.wr_calls == 0,
          "control between hello_ack and ota_none is ignored");
    CHECK(!fp_session_heartbeat_send(&s, 1), "no heartbeat between hello_ack and ota_none");

    /* ota_none starts operation; the frame ignored above was not consumed. */
    CHECK(fp_session_message_handle(&s, OTA_NONE), "ota_none");
    CHECK(s.running && app.ready_calls == 1 && app.user_seen == &g_user_tag,
          "running + on_ready(user)");
    CHECK(g_sent == 0, "ota_none itself triggers no frame");
    fp_session_message_handle(&s, early);
    CHECK(last_str_is("status", "applied") && app.cmd_calls == 1,
          "the early command is valid once running (its seq was not burnt)");
    free(early);
    CHECK(fp_session_heartbeat_send(&s, 7) && last_is("heartbeat"), "heartbeat now");

    /* OTA path that ends without reboot. */
    connect_only(&s, &cfg);
    CHECK(!fp_session_ota_failed_note(&s), "ota_failed_note before negotiation: no-op");
    CHECK(!s.running, "still not running");
    srv_ack(&s, "1", T_SNONCE);
    CHECK(fp_session_ota_failed_note(&s) && s.running, "negotiated -> running");
    CHECK(!fp_session_ota_failed_note(&s), "second note: already running");
}

/* test_unknown — unknown, misdirected and malformed frames. */
static void test_unknown(void) {
    t_section("unknown / misdirected / malformed frames");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);
    fp_session_t before = s;

    /* Every c2s type (and anything unknown) arriving at the device is ignored. */
    char buf[128];
    for (int i = 0; i < FP_MSG_COUNT; i++) {
        const fp_msg_meta_t *m = fp_msg_meta((fp_msg_type_t)i);
        if (m->dir != FP_DIR_C2S) continue;
        snprintf(buf, sizeof buf, "{\"v\":2,\"type\":\"%s\",\"ts\":1,\"msg_id\":\"m\"}",
                 m->name);
        CHECK(fp_session_message_handle(&s, buf), "c2s type %s is valid JSON", m->name);
        char *sg = srv_signed(&s, buf, 1000 + i);
        fp_session_message_handle(&s, sg);
        free(sg);
    }
    static const char *ignored[] = {
        "{}", "{\"type\":\"bogus\"}", "{\"type\":5}", "{\"type\":null}", "{\"v\":2}",
        "{\"type\":\"COMMAND\"}", "{\"Type\":\"ota_none\"}", "[]", "[{\"type\":\"command\"}]",
        "\"command\"", "17", "null", "true",
        "{\"type\":\"protocol_mismatch\",\"reason\":\"x\"}",
    };
    for (size_t i = 0; i < sizeof ignored / sizeof ignored[0]; i++)
        CHECK(fp_session_message_handle(&s, ignored[i]), "ignored frame %zu returns true", i);
    CHECK(g_sent == 0, "nothing was answered");
    CHECK(app.cmd_calls + app.wr_calls + app.ota_calls + app.ready_calls +
          app.log_calls + app.hist_calls + app.ack_calls + app.snap_calls == 0,
          "no callback ran");
    CHECK(memcmp(&before, &s, sizeof s) == 0, "session state is unchanged");

    static const char *invalid[] = {
        "", " ", "{", "}", "{\"type\":", "{\"type\":\"command\"", "{type:command}",
        "{'type':'command'}", "nonsense", "\x01\x02\x03", "{\"a\":1,}", "\xff\xfe",
        "{\"type\":\"command\",\"x\":\"unterminated}",
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++)
        CHECK(!fp_session_message_handle(&s, invalid[i]), "invalid JSON %zu -> false", i);
    CHECK(g_sent == 0 && memcmp(&before, &s, sizeof s) == 0,
          "invalid JSON leaves no trace");

    /* A signed frame cut off anywhere is either unparsable or fails the MAC. */
    char *good = srv_signed(&s, CMD("cut"), 1);
    size_t n = strlen(good);
    int applied = 0;
    for (size_t cut = 0; cut < n; cut++) {
        char *part = malloc(cut + 1);
        memcpy(part, good, cut);
        part[cut] = '\0';
        fp_session_message_handle(&s, part);
        free(part);
        applied += app.cmd_calls;
        app.cmd_calls = 0;
    }
    CHECK(applied == 0, "no truncation of a signed command is executed");
    CHECK(s.replay_s2c.last == 0, "truncated frames do not consume the sequence");
    reset_rec();
    fp_session_message_handle(&s, good);
    CHECK(app.cmd_calls == 1 && last_str_is("status", "applied"),
          "the complete frame is still accepted afterwards");
    free(good);
}

/* test_oversized — very large and very deep frames. */
static void test_oversized(void) {
    t_section("oversized frames");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);

    /* 2000 nested arrays: beyond the parser's nesting limit -> invalid JSON. */
    size_t depth = 2000;
    char *deep = malloc(2 * depth + 64);
    size_t o = (size_t)sprintf(deep, "{\"type\":\"command\",\"x\":");
    memset(deep + o, '[', depth); o += depth;
    memset(deep + o, ']', depth); o += depth;
    strcpy(deep + o, "}");
    CHECK(!fp_session_message_handle(&s, deep), "2000 levels: rejected by the parser");
    CHECK(g_sent == 0, "no reply to an unparsable frame");
    free(deep);

    /* 500 levels inside a control message: parsed, hashed, rejected (unsigned). */
    depth = 500;
    deep = malloc(2 * depth + 128);
    o = (size_t)sprintf(deep, "{\"v\":2,\"type\":\"command\",\"ts\":1,\"msg_id\":\"d\","
                              "\"command\":\"x\",\"auth\":{\"kid\":\"1\",\"seq\":1,"
                              "\"mac\":\"AAAAAAAAAAAAAAAAAAAAAA==\"},\"x\":");
    memset(deep + o, '[', depth); o += depth;
    memset(deep + o, ']', depth); o += depth;
    strcpy(deep + o, "}");
    CHECK(fp_session_message_handle(&s, deep), "500 levels: parsed");
    CHECK(last_str_is("status", "rejected") && last_str_is("error", "auth_failed"),
          "deep forged command is rejected");
    free(deep);

    /* 200 kB string member in a forged command. */
    size_t big = 200000;
    char *huge = malloc(big + 256);
    o = (size_t)sprintf(huge, "{\"v\":2,\"type\":\"command\",\"ts\":1,\"msg_id\":\"h\","
                              "\"command\":\"set_state\",\"pad\":\"");
    memset(huge + o, 'A', big); o += big;
    strcpy(huge + o, "\"}");
    reset_rec();
    CHECK(fp_session_message_handle(&s, huge), "200 kB frame parsed");
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"),
          "200 kB unsigned command rejected");
    /* The same frame correctly signed is processed normally. */
    reset_rec();
    CHECK(srv_send(&s, huge, 1) && app.cmd_calls == 1 && last_str_is("status", "applied"),
          "200 kB signed command accepted");
    free(huge);

    /* Very long msg_id is echoed completely (no fixed-size copy in between). */
    char *req = malloc(70000);
    o = (size_t)sprintf(req, "{\"v\":2,\"type\":\"dp_read\",\"ts\":1,\"msg_id\":\"");
    memset(req + o, 'm', 60000); o += 60000;
    strcpy(req + o, "\"}");
    reset_rec();
    fp_session_message_handle(&s, req);
    cJSON *r = last();
    CHECK(r && strlen(t_str(r, "in_reply_to")) == 60000, "60 kB msg_id echoed in full");
    cJSON_Delete(r);
    free(req);

    /* dp_read with 20000 names is passed through to the application. */
    char *names = malloc(20000 * 12 + 128);
    o = (size_t)sprintf(names, "{\"v\":2,\"type\":\"dp_read\",\"ts\":1,\"msg_id\":\"n\","
                               "\"names\":[");
    for (int i = 0; i < 20000; i++) o += (size_t)sprintf(names + o, "%s\"N%d\"", i ? "," : "", i);
    strcpy(names + o, "]}");
    reset_rec();
    CHECK(fp_session_message_handle(&s, names) && app.snap_names == 20000,
          "20000 names reach fill_snapshot");
    free(names);
}

/* test_command — command handling and its error replies. */
static void test_command(void) {
    t_section("command");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);

    CHECK(srv_send(&s, CMD("cmd-1"), 1), "signed command handled");
    cJSON *r = last();
    CHECK(g_sent == 1 && strcmp(t_str(r, "type"), "command_result") == 0, "one result");
    CHECK(t_num(r, "v", 0) == 2 && strcmp(t_str(r, "serial"), T_SERIAL) == 0, "envelope");
    CHECK(strcmp(t_str(r, "in_reply_to"), "cmd-1") == 0 && !t_has(r, "msg_id"),
          "correlated via in_reply_to");
    CHECK(strcmp(t_str(r, "status"), "applied") == 0 && !t_has(r, "error"), "applied");
    CHECK(strcmp(t_str(r, "command"), "set_state") == 0 && t_count_key(r, "command") == 1,
          "command name echoed once");
    CHECK(!t_has(r, "auth"), "results are unsigned (auth=none)");
    cJSON_Delete(r);
    CHECK(app.cmd_calls == 1 && strcmp(app.cmd_name, "set_state") == 0 &&
          app.user_seen == &g_user_tag, "on_command saw the message and user pointer");

    /* The application may set "command" itself — no duplicate member then. */
    app.cmd_sets_command = true;
    srv_send(&s, CMD("cmd-2"), 2);
    r = last();
    CHECK(t_count_key(r, "command") == 1 && strcmp(t_str(r, "command"), "from_app") == 0,
          "application-provided command name is kept");
    cJSON_Delete(r);
    app.cmd_sets_command = false;

    /* Unsigned / forged / tampered: always answered, never executed. */
    reset_rec();
    fp_session_message_handle(&s, CMD("cmd-3"));
    r = last();
    CHECK(app.cmd_calls == 0 && g_sent == 1, "unsigned command: reply, no execution");
    CHECK(strcmp(t_str(r, "status"), "rejected") == 0 &&
          strcmp(t_str(r, "error"), "auth_failed") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "cmd-3") == 0 &&
          strcmp(t_str(r, "command"), "set_state") == 0, "rejected/auth_failed reply");
    cJSON_Delete(r);

    char *sg = srv_signed(&s, CMD("cmd-4"), 3);
    char *pos = strstr(sg, "Auto");
    memcpy(pos, "Off ", 4);                       /* tamper with the signed body */
    reset_rec();
    fp_session_message_handle(&s, sg);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"), "tampered body");
    free(sg);
    CHECK(s.replay_s2c.last == 2, "a failed MAC does not move the replay window");

    /* Forged high seq must not lock out the genuine next frame. */
    fp_session_message_handle(&s,
        "{\"v\":2,\"type\":\"command\",\"ts\":5,\"msg_id\":\"f\",\"command\":\"x\","
        "\"auth\":{\"kid\":\"1\",\"seq\":1000000,\"mac\":\"AAAAAAAAAAAAAAAAAAAAAA==\"}}");
    reset_rec();
    srv_send(&s, CMD("cmd-5"), 3);
    CHECK(app.cmd_calls == 1 && last_str_is("status", "applied"),
          "genuine seq 3 accepted after a forged seq 1000000");

    /* Wrong kid, wrong key, frame of another device / direction. */
    cJSON *m = cJSON_Parse(CMD("cmd-6"));
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "2", 10, "s2c", T_DID, s.server_nonce,
                         s.client_nonce);
    char *txt = cJSON_PrintUnformatted(m);
    reset_rec(); fp_session_message_handle(&s, txt);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"), "other kid");
    free(txt);
    uint8_t k2[32];
    memcpy(k2, T_KEY, 32); k2[5] ^= 0x10;
    fp_auth_message_sign(m, k2, 32, "1", 10, "s2c", T_DID, s.server_nonce, s.client_nonce);
    txt = cJSON_PrintUnformatted(m);
    reset_rec(); fp_session_message_handle(&s, txt);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"), "other key");
    free(txt);
    fp_auth_message_sign(m, T_KEY, 32, "1", 10, "c2s", T_DID, s.server_nonce,
                         s.client_nonce);
    txt = cJSON_PrintUnformatted(m);
    reset_rec(); fp_session_message_handle(&s, txt);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"),
          "frame signed in c2s direction (reflection)");
    free(txt);
    fp_auth_message_sign(m, T_KEY, 32, "1", 10, "s2c", "esp32-000000000000",
                         s.server_nonce, s.client_nonce);
    txt = cJSON_PrintUnformatted(m);
    reset_rec(); fp_session_message_handle(&s, txt);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"),
          "frame signed for another device");
    free(txt);
    cJSON_Delete(m);
    CHECK(s.replay_s2c.last == 3, "none of the rejects consumed seq 10");

    /* Odd but authentic requests. */
    reset_rec();
    srv_send(&s, "{\"v\":2,\"type\":\"command\",\"ts\":5,\"command\":\"restart\"}", 10);
    r = last();
    CHECK(app.cmd_calls == 1 && r && !t_has(r, "in_reply_to"),
          "no msg_id -> result without in_reply_to");
    cJSON_Delete(r);
    reset_rec();
    srv_send(&s, "{\"v\":2,\"type\":\"command\",\"ts\":5,\"msg_id\":7,\"command\":9}", 11);
    r = last();
    CHECK(r && !t_has(r, "in_reply_to") && strcmp(t_str(r, "command"), "") == 0 &&
          t_has(r, "command"), "non-string msg_id/command -> empty command echoed");
    cJSON_Delete(r);

    /* Transport refusing the reply must not disturb the session. */
    g_send_ok = false;
    CHECK(srv_send(&s, CMD("cmd-7"), 12), "handler result independent of transport");
    g_send_ok = true;
    CHECK(s.running && s.replay_s2c.last == 12, "state consistent after send failure");

    /* Without an application handler commands are refused, but answered. */
    cfg.on_command = NULL;
    reset_rec();
    srv_send(&s, CMD("cmd-8"), 13);
    CHECK(last_str_is("status", "rejected") && last_str_is("error", "unknown_command") &&
          last_str_is("in_reply_to", "cmd-8"), "no on_command -> unknown_command");
}

/* test_replay_window — sequence rules across frames and message types. */
static void test_replay_window(void) {
    t_section("replay window");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);

    char *f1 = srv_signed(&s, CMD("r1"), 1);
    fp_session_message_handle(&s, f1);
    CHECK(app.cmd_calls == 1, "seq 1 accepted");
    fp_session_message_handle(&s, f1);
    CHECK(app.cmd_calls == 1 && last_str_is("status", "rejected") &&
          last_str_is("error", "auth_failed"), "identical frame replayed -> rejected");
    free(f1);

    srv_send(&s, CMD("r0"), 0);
    CHECK(app.cmd_calls == 1, "seq 0 is never accepted");
    srv_send(&s, CMD("rn"), -5);
    CHECK(app.cmd_calls == 1, "negative seq is never accepted");
    srv_send(&s, CMD("r2"), 2);
    CHECK(app.cmd_calls == 2, "seq 2 (last+1) accepted");
    srv_send(&s, CMD("r50"), 50);
    CHECK(app.cmd_calls == 3, "gap to 50 accepted");
    srv_send(&s, CMD("r49"), 49);
    CHECK(app.cmd_calls == 3, "49 after 50 rejected");
    srv_send(&s, CMD("r50b"), 50);
    CHECK(app.cmd_calls == 3, "new frame reusing seq 50 rejected");
    srv_send(&s, CMD("r51"), 51);
    CHECK(app.cmd_calls == 4, "51 accepted");

    /* One window for ALL signed s2c types. */
    srv_send(&s, WRITE("w52"), 52);
    CHECK(app.wr_calls == 1, "dp_write seq 52 accepted");
    srv_send(&s, CMD("r52"), 52);
    CHECK(app.cmd_calls == 4, "command cannot reuse the seq of a dp_write");
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"msg_id\":\"h\"}", 53);
    CHECK(app.hist_calls == 1, "history_read seq 53 accepted");
    srv_send(&s, WRITE("w53"), 53);
    CHECK(app.wr_calls == 1, "dp_write cannot reuse the seq of a history_read");
    srv_send(&s, "{\"v\":2,\"type\":\"ota_cancel\",\"ts\":5,\"reason\":\"x\"}", 54);
    CHECK(s.replay_s2c.last == 54, "verified ota_cancel consumes its seq");
    srv_send(&s, CMD("r54"), 54);
    CHECK(app.cmd_calls == 4, "command cannot reuse the seq of an ota_cancel");

    /* auth.seq must be a number. */
    char *sg = srv_signed(&s, CMD("rs"), 60);
    char *p = strstr(sg, "\"seq\":60");
    CHECK(p != NULL, "signed text carries seq 60");
    if (p) {
        char alt[2048];
        snprintf(alt, sizeof alt, "%.*s\"seq\":\"60\"%s", (int)(p - sg), sg, p + 8);
        reset_rec();
        fp_session_message_handle(&s, alt);
        CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"),
              "seq given as string is rejected");
    }
    free(sg);
}

/* test_dp_write — dp_write handling. */
static void test_dp_write(void) {
    t_section("dp_write");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);

    srv_send(&s, WRITE("w1"), 1);
    cJSON *r = last();
    CHECK(g_sent == 1 && strcmp(t_str(r, "type"), "dp_write_result") == 0, "one result");
    CHECK(strcmp(t_str(r, "status"), "applied") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "w1") == 0 && !t_has(r, "errors"), "applied");
    cJSON_Delete(r);
    CHECK(app.wr_calls == 1 && !app.wr_dp_null && app.wr_value == 2 &&
          app.user_seen == &g_user_tag, "on_dp_write got the dp object");

    reset_rec();
    fp_session_message_handle(&s, WRITE("w2"));
    r = last();
    const cJSON *errs = cJSON_GetObjectItemCaseSensitive(r, "errors");
    CHECK(app.wr_calls == 0, "unsigned dp_write is not applied");
    CHECK(strcmp(t_str(r, "status"), "rejected") == 0 && cJSON_IsObject(errs) &&
          strcmp(t_str(errs, "_"), "auth_failed") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "w2") == 0, "rejected with errors._=auth_failed");
    cJSON_Delete(r);

    char *sg = srv_signed(&s, WRITE("w3"), 2);
    char *pos = strstr(sg, "\"Fon_Mode\":2");
    pos[11] = '9';                                 /* change the written value */
    reset_rec();
    fp_session_message_handle(&s, sg);
    CHECK(app.wr_calls == 0 && last_str_is("status", "rejected"), "tampered value");
    free(sg);

    reset_rec();
    srv_send(&s, "{\"v\":2,\"type\":\"dp_write\",\"ts\":5,\"msg_id\":\"w4\"}", 2);
    CHECK(app.wr_calls == 1 && app.wr_dp_null,
          "authentic dp_write without dp: callback decides (dp = NULL)");

    cfg.on_dp_write = NULL;
    reset_rec();
    srv_send(&s, WRITE("w5"), 3);
    CHECK(last_is("dp_write_result") && last_str_is("status", "rejected") &&
          last_str_is("in_reply_to", "w5"), "no on_dp_write -> rejected");
}

/* test_dp_read_report — dp_read, periodic and on-change reports, heartbeat. */
static void test_dp_read_report(void) {
    t_section("dp_read / dp_report / heartbeat");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);

    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"dp_read\",\"ts\":1,\"msg_id\":\"r1\"}");
    cJSON *r = last();
    const cJSON *dp = cJSON_GetObjectItemCaseSensitive(r, "dp");
    CHECK(strcmp(t_str(r, "type"), "dp_report") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "r1") == 0, "dp_report in reply");
    CHECK(cJSON_IsObject(dp) && t_num(dp, "Fon_Current_Pressure", 0) == 3.25 &&
          t_num(dp, "Fon_Current_State", 0) == 3, "snapshot values");
    CHECK(t_has(r, "seq") && t_num(r, "seq", -1) == 0, "first report seq 0");
    CHECK(!t_has(r, "auth") && !t_has(r, "msg_id"), "report unsigned, no msg_id");
    cJSON_Delete(r);
    CHECK(app.snap_names == -1, "no names member -> full snapshot (NULL)");

    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"msg_id\":\"r2\",\"names\":[]}");
    CHECK(app.snap_names == -1, "names [] -> full snapshot (NULL)");
    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"msg_id\":\"r3\","
                                  "\"names\":[\"A\",\"B\",\"C\"]}");
    CHECK(app.snap_names == 3, "names list is handed to fill_snapshot");
    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"msg_id\":\"r4\",\"names\":\"A\"}");
    CHECK(app.snap_names == -1, "names not an array -> full snapshot");
    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"msg_id\":\"r5\",\"names\":{\"A\":1}}");
    CHECK(app.snap_names == -1, "names object -> full snapshot");
    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"names\":null}");
    r = last();
    CHECK(app.snap_names == -1 && r && !t_has(r, "in_reply_to"),
          "names null, no msg_id -> full snapshot, uncorrelated");
    CHECK(t_num(r, "seq", -1) == 5, "report seq counts every report (now 5)");
    cJSON_Delete(r);
    CHECK(app.snap_calls == 6 && app.user_seen == &g_user_tag, "six snapshots taken");

    /* Periodic full report and on-change report share the sequence. */
    CHECK(fp_session_dp_report_send(&s, NULL), "periodic report sent");
    r = last();
    CHECK(t_num(r, "seq", -1) == 6 && !t_has(r, "in_reply_to"), "periodic: seq 6");
    cJSON_Delete(r);
    int sent = g_sent;
    app.chg_count = 0;
    CHECK(fp_session_dp_changes_send(&s) && g_sent == sent && app.chg_calls == 1,
          "no changes -> nothing sent, still true");
    CHECK(s.report_seq == 7, "an empty change poll does not consume a seq");
    app.chg_count = 2;
    CHECK(fp_session_dp_changes_send(&s) && g_sent == sent + 1, "changes -> one report");
    r = last();
    dp = cJSON_GetObjectItemCaseSensitive(r, "dp");
    CHECK(t_num(r, "seq", -1) == 7 && cJSON_GetArraySize(dp) == 2 &&
          strcmp(t_str(r, "type"), "dp_report") == 0, "on-change report: seq 7, 2 points");
    cJSON_Delete(r);
    app.chg_count = -1;
    sent = g_sent;
    CHECK(fp_session_dp_changes_send(&s) && g_sent == sent, "negative count = nothing");
    cfg.fill_changes = NULL;
    CHECK(fp_session_dp_changes_send(&s) && g_sent == sent, "no fill_changes: no-op true");

    g_send_ok = false;
    CHECK(!fp_session_dp_report_send(&s, "x"), "transport refusal reported");
    g_send_ok = true;

    cfg.fill_snapshot = NULL;
    CHECK(fp_session_dp_report_send(&s, "rep"), "report without fill_snapshot");
    r = last();
    dp = cJSON_GetObjectItemCaseSensitive(r, "dp");
    CHECK(cJSON_IsObject(dp) && cJSON_GetArraySize(dp) == 0 &&
          strcmp(t_str(r, "in_reply_to"), "rep") == 0, "empty dp object, in_reply_to kept");
    cJSON_Delete(r);

    /* Heartbeat. */
    CHECK(fp_session_heartbeat_send(&s, 4000000000u), "heartbeat sent");
    r = last();
    CHECK(strcmp(t_str(r, "type"), "heartbeat") == 0 &&
          t_num(r, "uptime_s", 0) == 4000000000.0 &&
          strcmp(t_str(r, "fw_version"), "4.44.0") == 0, "heartbeat body (u32 uptime)");
    CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r, "fault_active")),
          "no fault probe -> fault_active false");
    CHECK(!t_has(r, "msg_id") && !t_has(r, "in_reply_to") && !t_has(r, "auth") &&
          strcmp(t_str(r, "serial"), T_SERIAL) == 0, "heartbeat envelope");
    cJSON_Delete(r);
    g_send_ok = false;
    CHECK(!fp_session_heartbeat_send(&s, 1), "heartbeat: transport refusal reported");
    g_send_ok = true;
}

/* test_log_history — log_read(_prev), log_ack_prev, history_read. */
static void test_log_history(void) {
    t_section("log_read / log_ack_prev / history_read");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);
    long q = 0;

    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"l1\"}", ++q);
    cJSON *r = last();
    CHECK(strcmp(t_str(r, "type"), "log_batch") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "l1") == 0 && t_num(r, "boot_id", 0) == 77 &&
          cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(r, "records")), "log_batch reply");
    cJSON_Delete(r);
    CHECK(app.log_calls == 1 && app.log_since == 0 && app.log_level == 0 &&
          app.log_max == FP_LOG_BATCH_DEFAULT_RECORDS && !app.log_prev &&
          app.user_seen == &g_user_tag, "defaults: since 0, all levels, 64 records");

    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"l2\","
                 "\"since_seq\":4000000000,\"min_level\":3,\"max_records\":17}", ++q);
    CHECK(app.log_since == 4000000000u && app.log_level == 3 && app.log_max == 17 &&
          !app.log_prev, "explicit parameters forwarded");
    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"max_records\":128}", ++q);
    CHECK(app.log_max == 128, "max_records 128 = limit, unchanged");
    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"max_records\":129}", ++q);
    CHECK(app.log_max == FP_LOG_BATCH_MAX_RECORDS, "max_records 129 clamped to 128");
    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"max_records\":60000}", ++q);
    CHECK(app.log_max == FP_LOG_BATCH_MAX_RECORDS, "max_records 60000 clamped to 128");
    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"max_records\":\"9\","
                 "\"since_seq\":\"9\",\"min_level\":null}", ++q);
    CHECK(app.log_max == FP_LOG_BATCH_DEFAULT_RECORDS && app.log_since == 0 &&
          app.log_level == 0, "wrongly typed parameters fall back to the defaults");

    srv_send(&s, "{\"v\":2,\"type\":\"log_read_prev\",\"ts\":5,\"msg_id\":\"lp\"}", ++q);
    CHECK(app.log_prev && last_is("log_batch") && last_str_is("in_reply_to", "lp"),
          "log_read_prev -> prev_boot=true");

    reset_rec();
    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"u\"}");
    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"log_read_prev\",\"ts\":5}");
    CHECK(g_sent == 0 && app.log_calls == 0, "unsigned log pulls: dropped silently");

    /* log_ack_prev */
    app.ack_result = true;
    srv_send(&s, "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,\"msg_id\":\"a1\","
                 "\"boot_id\":4000000001}", ++q);
    r = last();
    CHECK(app.ack_calls == 1 && app.ack_boot == 4000000001u, "boot_id forwarded");
    CHECK(strcmp(t_str(r, "type"), "log_ack_result") == 0 &&
          cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok")) &&
          strcmp(t_str(r, "in_reply_to"), "a1") == 0, "log_ack_result ok=true");
    cJSON_Delete(r);
    app.ack_result = false;
    srv_send(&s, "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,\"msg_id\":\"a2\"}", ++q);
    r = last();
    CHECK(app.ack_boot == 0 && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r, "ok")),
          "missing boot_id -> 0, callback result false -> ok=false");
    cJSON_Delete(r);
    reset_rec();
    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,"
                                  "\"msg_id\":\"a3\",\"boot_id\":1}");
    CHECK(g_sent == 0 && app.ack_calls == 0, "unsigned log_ack_prev: dropped silently");

    /* history_read */
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"msg_id\":\"h1\"}", ++q);
    r = last();
    CHECK(app.hist_calls == 1 && app.hist_since == 0 &&
          app.hist_max == FP_HISTORY_DEFAULT_SAMPLES, "history defaults: since 0, 100");
    CHECK(strcmp(t_str(r, "type"), "history_batch") == 0 &&
          strcmp(t_str(r, "in_reply_to"), "h1") == 0 && t_num(r, "next_seq", 0) == 9,
          "history_batch reply");
    cJSON_Delete(r);
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"since_seq\":123456,"
                 "\"max_samples\":120}", ++q);
    CHECK(app.hist_since == 123456 && app.hist_max == 120, "120 = limit, unchanged");
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"max_samples\":121}", ++q);
    CHECK(app.hist_max == FP_HISTORY_MAX_SAMPLES, "121 clamped to 120");
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"max_samples\":4000000000}",
             ++q);
    CHECK(app.hist_max == FP_HISTORY_MAX_SAMPLES, "4e9 clamped to 120");
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"max_samples\":1}", ++q);
    CHECK(app.hist_max == 1, "small values pass");
    reset_rec();
    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5}");
    CHECK(g_sent == 0 && app.hist_calls == 0, "unsigned history_read: dropped silently");

    /* Without application callbacks the session answers with empty batches. */
    cfg.fill_log_batch = NULL; cfg.fill_history_batch = NULL; cfg.on_log_ack_prev = NULL;
    srv_send(&s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"e1\"}", ++q);
    r = last();
    const cJSON *recs = cJSON_GetObjectItemCaseSensitive(r, "records");
    CHECK(strcmp(t_str(r, "type"), "log_batch") == 0 && t_has(r, "boot_id") &&
          t_num(r, "boot_id", -1) == 0 && cJSON_IsArray(recs) &&
          cJSON_GetArraySize(recs) == 0, "no fill_log_batch -> boot_id 0, records []");
    cJSON_Delete(r);
    srv_send(&s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"msg_id\":\"e2\"}", ++q);
    r = last();
    const cJSON *sm = cJSON_GetObjectItemCaseSensitive(r, "samples");
    CHECK(strcmp(t_str(r, "type"), "history_batch") == 0 && cJSON_IsArray(sm) &&
          cJSON_GetArraySize(sm) == 0 && t_num(r, "next_seq", 0) == 1,
          "no fill_history_batch -> samples [], next_seq 1");
    cJSON_Delete(r);
    srv_send(&s, "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,\"msg_id\":\"e3\","
                 "\"boot_id\":5}", ++q);
    r = last();
    CHECK(strcmp(t_str(r, "type"), "log_ack_result") == 0 &&
          cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r, "ok")),
          "no on_log_ack_prev -> ok=false");
    cJSON_Delete(r);
}

#define OTA_AVAIL(url)                                                            \
    "{\"v\":2,\"type\":\"ota_available\",\"ts\":5,\"in_reply_to\":\"chk-1\","     \
    "\"target_version\":\"4.45.0\",\"url\":\"" url "\",\"size\":1500000,"         \
    "\"crc32\":1234,\"sha256\":\"ab\",\"mandatory\":true}"

/* test_ota — ota_available / ota_cancel / ota_none handling. */
static void test_ota(void) {
    t_section("OTA flow");
    fp_config_t cfg = full_cfg();
    fp_session_t s;

    /* Normal flow: ota_available is the answer to ota_check, i.e. it arrives
     * negotiated-but-not-running and must be verified. */
    connect_only(&s, &cfg);
    srv_ack(&s, "1", T_SNONCE);
    reset_rec();
    CHECK(srv_send(&s, OTA_AVAIL("https://ota.example/a.bin"), 1), "ota_available handled");
    CHECK(app.ota_calls == 1 && strcmp(app.ota_url, "https://ota.example/a.bin") == 0 &&
          app.user_seen == &g_user_tag, "on_ota got the verified message");
    CHECK(!s.running && app.ready_calls == 0 && g_sent == 0,
          "ota_available does not start operation and sends nothing itself");
    CHECK(fp_session_ota_failed_note(&s) && s.running,
          "a refused/failed update continues into normal operation");

    /* Unsigned, tampered and replayed offers never reach the application. */
    bring_up(&s, &cfg);
    fp_session_message_handle(&s, OTA_AVAIL("https://evil.example/x.bin"));
    CHECK(app.ota_calls == 0, "unsigned ota_available ignored");
    char *sg = srv_signed(&s, OTA_AVAIL("https://ota.example/a.bin"), 1);
    char *tam = strdup(sg);
    memcpy(strstr(tam, "ota.example"), "0ta.example", 11);
    fp_session_message_handle(&s, tam);
    CHECK(app.ota_calls == 0, "url tampered -> ignored");
    free(tam);
    tam = strdup(sg);
    memcpy(strstr(tam, "\"sha256\":\"ab\""), "\"sha256\":\"ac\"", 13);
    fp_session_message_handle(&s, tam);
    CHECK(app.ota_calls == 0, "sha256 tampered -> ignored");
    free(tam);
    tam = strdup(sg);
    memcpy(strstr(tam, "\"size\":1500000"), "\"size\":1500001", 14);
    fp_session_message_handle(&s, tam);
    CHECK(app.ota_calls == 0, "size tampered -> ignored");
    free(tam);
    CHECK(g_sent == 0, "rejected offers are not answered");
    fp_session_message_handle(&s, sg);
    CHECK(app.ota_calls == 1, "genuine offer accepted");
    fp_session_message_handle(&s, sg);
    CHECK(app.ota_calls == 1, "replayed offer ignored");
    free(sg);

    /* Offer recorded in one connection is worthless in the next one. */
    sg = srv_signed(&s, OTA_AVAIL("https://ota.example/b.bin"), 2);
    fp_session_reset(&s);
    fp_session_hello_send(&s);
    srv_ack(&s, "1", T_SNONCE);            /* even with the same server nonce */
    fp_session_message_handle(&s, sg);
    CHECK(app.ota_calls == 1, "offer from the previous connection ignored");
    free(sg);

    /* No on_ota bound: verified offer is consumed without effect. */
    cfg.on_ota = NULL;
    CHECK(srv_send(&s, OTA_AVAIL("https://ota.example/c.bin"), 1) &&
          s.replay_s2c.last == 1, "no on_ota: verified, no crash");
    cfg.on_ota = cb_ota;

    /* ota_cancel: verified and ignored (not implemented), unsigned ignored. */
    reset_rec();
    fp_session_message_handle(&s, "{\"v\":2,\"type\":\"ota_cancel\",\"ts\":5}");
    CHECK(s.replay_s2c.last == 1 && g_sent == 0, "unsigned ota_cancel ignored");
    srv_send(&s, "{\"v\":2,\"type\":\"ota_cancel\",\"ts\":5,\"reason\":\"x\"}", 2);
    CHECK(s.replay_s2c.last == 2 && g_sent == 0 && app.ota_calls == 0,
          "signed ota_cancel verified, no reply");
}

/* test_reconnect_close — reset/close semantics and cross-connection replay. */
static void test_reconnect_close(void) {
    t_section("reconnect / close");
    fp_config_t cfg = full_cfg();
    fp_session_t s;
    bring_up(&s, &cfg);
    srv_send(&s, CMD("a"), 7);
    fp_session_dp_report_send(&s, NULL);
    char *old = srv_signed(&s, CMD("old"), 8);
    char oldn[32];
    snprintf(oldn, sizeof oldn, "%s", s.client_nonce);

    fp_session_reset(&s);
    CHECK(!s.running && !s.negotiated && s.c2s_seq == 0 && s.report_seq == 0 &&
          s.replay_s2c.last == 0, "reset: flags and counters cleared");
    CHECK(s.server_nonce[0] == 0 && s.client_nonce[0] == 0 && s.kid[0] == 0,
          "reset: nonces/kid emptied");
    CHECK(s.cfg == &cfg && s.send == cap_send, "reset keeps the binding");
    reset_rec();
    CHECK(!fp_session_heartbeat_send(&s, 1) && g_sent == 0, "no heartbeat after reset");
    fp_session_message_handle(&s, old);
    CHECK(g_sent == 0 && app.cmd_calls == 0, "old command ignored (not running)");

    /* New connection, same server nonce: the fresh client nonce alone must make
     * every frame of the old connection invalid. */
    fp_session_hello_send(&s);
    CHECK(strcmp(s.client_nonce, oldn) != 0, "new connection, new client nonce");
    srv_ack(&s, "1", T_SNONCE);
    cJSON *oc = last();
    CHECK(t_num(cJSON_GetObjectItemCaseSensitive(oc, "auth"), "seq", 0) == 1,
          "c2s sequence restarts at 1");
    cJSON_Delete(oc);
    fp_session_message_handle(&s, OTA_NONE);
    reset_rec();
    fp_session_message_handle(&s, old);
    CHECK(app.cmd_calls == 0 && last_str_is("error", "auth_failed"),
          "frame of the previous connection is rejected");
    free(old);
    srv_send(&s, CMD("new"), 1);
    CHECK(app.cmd_calls == 1, "seq 1 is fresh again in the new connection");
    fp_session_dp_report_send(&s, NULL);
    cJSON *r = last();
    CHECK(t_num(r, "seq", -1) == 0, "report sequence restarts at 0");
    cJSON_Delete(r);

    /* close wipes the complete buffers, not just the first byte. */
    char longn[64];
    memset(longn, 'S', 63); longn[63] = '\0';
    srv_ack(&s, "kid-kid-kid-kid", longn);
    CHECK(strlen(s.server_nonce) == 63 && strlen(s.kid) == 15, "buffers filled");
    fp_session_close(&s);
    bool wiped = true;
    for (size_t i = 0; i < sizeof s.server_nonce; i++) wiped &= s.server_nonce[i] == 0;
    for (size_t i = 0; i < sizeof s.client_nonce; i++) wiped &= s.client_nonce[i] == 0;
    for (size_t i = 0; i < sizeof s.kid; i++) wiped &= s.kid[i] == 0;
    CHECK(wiped, "close zeroizes server nonce, client nonce and kid completely");
    CHECK(!s.running && !s.negotiated && s.c2s_seq == 0 && s.report_seq == 0 &&
          s.replay_s2c.last == 0, "close clears flags and counters");
    CHECK(s.cfg == &cfg && s.send == cap_send, "close keeps the binding");
    fp_session_close(&s);
    CHECK(!s.running, "closing twice is harmless");

    /* The slot is reusable. */
    reset_rec();
    CHECK(fp_session_hello_send(&s) && last_is("hello"), "hello after close");
    srv_ack(&s, "1", T_SNONCE);
    fp_session_message_handle(&s, OTA_NONE);
    srv_send(&s, CMD("again"), 1);
    CHECK(s.running && app.cmd_calls == 1, "session fully usable after close");
}

/* test_minimal_cfg — a configuration without any callback must not crash. */
static void test_minimal_cfg(void) {
    t_section("configuration without callbacks");
    fp_config_t cfg = {0};
    cfg.device_id = T_DID; cfg.serial = T_SERIAL; cfg.auth_kid = "1";
    cfg.auth_key = T_KEY; cfg.auth_key_len = sizeof T_KEY; cfg.fw_version = "1.0.0";
    fp_session_t s;
    connect_only(&s, &cfg);
    srv_ack(&s, "1", T_SNONCE);
    CHECK(fp_session_message_handle(&s, OTA_NONE) && s.running, "ota_none without on_ready");
    reset_rec();
    srv_send(&s, CMD("c"), 1);
    srv_send(&s, WRITE("w"), 2);
    srv_send(&s, OTA_AVAIL("https://ota.example/a.bin"), 3);
    fp_session_message_handle(&s, "{\"type\":\"dp_read\",\"msg_id\":\"r\"}");
    CHECK(g_sent == 3, "command, dp_write and dp_read answered");
    CHECK(fp_session_heartbeat_send(&s, 1) && fp_session_dp_report_send(&s, NULL) &&
          fp_session_dp_changes_send(&s), "periodic senders work");
    cJSON *r = last();
    CHECK(r && strcmp(t_str(r, "type"), "dp_report") == 0, "last frame is the report");
    cJSON_Delete(r);
}

int main(void) {
    test_lifecycle();
    test_hello_ack();
    test_ordering();
    test_unknown();
    test_oversized();
    test_command();
    test_replay_window();
    test_dp_write();
    test_dp_read_report();
    test_log_history();
    test_ota();
    test_reconnect_close();
    test_minimal_cfg();
    return t_done("SESSION FSM TEST");
}
