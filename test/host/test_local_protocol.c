// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/local_server/local_protocol.c — the Fountain v2.2
 * session of the local maintenance server, driven frame by frame the way
 * local_server.c's worker does. Built against the REAL protocol component
 * (fp_session / fp_envelope / fp_auth / fountain_msgs), the real datapoint
 * store and cJSON; only the transport (local_server_session_send/_close) and
 * the shared application logic (task_com_apply_*, task_com_fill_*) are test
 * doubles that record what reached them.
 *
 * The test plays the maintenance client: it answers hello with hello_ack,
 * checks the signed ota_check, sends ota_none and then signed / unsigned /
 * forged / replayed / malformed requests.
 *
 * Covered: hello content, handshake and state promotion, authentication and
 * anti-replay of every control message, the "control only while running"
 * gate, clamping of request sizes, malformed JSON strikes, unknown and
 * wrong-direction message types, structurally hostile but valid JSON, the
 * isolation contract towards the cloud session (callbacks left NULL, on-change
 * baseline untouched), reconnect on the same slot.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tcheck.h"
#include "cJSON.h"
#include "datapoints.h"
#include "factory_config.h"
#include "fp_auth.h"
#include "fp_session.h"
#include "local_buffer_pool.h"
#include "local_protocol.h"
#include "local_server.h"
#include "stubs_common.h"
#include "task_com.h"

/* ---- test doubles --------------------------------------------------------- */

int64_t fp_now_ms(void) { return 1767225600000LL; }

static factory_config_t s_stFc = {
    .from_factory = true,
    .serial       = 0x000001C0C01FA82AULL,
    .device_id    = "esp32-a1b2c3d4e5f6",
    .hw_rev       = "rev-1.1",
    .hmac_kid     = "7",
    .hmac_key     = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
                      0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
                      0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f },
    .bearer       = "cloud-bearer-must-not-leak",
};
const factory_config_t *factory_config_get(void) { return &s_stFc; }

/* Transport: capture every frame the session sends. */
#define TX_CAP 32768
static char s_acTx[TX_CAP];
static int  s_slTxCount;
static bool s_bSendOk = true;
static int  s_slCloseCalls;
static local_session_t *s_pstCloseArg;

bool local_server_session_send(local_session_t *s, const char *json)
{
    (void)s;
    if (!s_bSendOk) return false;
    s_slTxCount++;
    snprintf(s_acTx, sizeof s_acTx, "%s", json);
    return true;
}
void local_server_session_close(local_session_t *s)
{
    s_slCloseCalls++;
    s_pstCloseArg = s;
}

/* Shared application logic (task_com): record the call, answer "applied". */
static struct {
    int  cmd_calls;  char cmd_name[32]; char cmd_target[16];
    int  wr_calls;   bool wr_dp_null;   char wr_dp[256];
    int  log_calls;  uint32_t log_since; uint8_t log_lvl; uint16_t log_max; bool log_prev;
    int  ack_calls;  uint32_t ack_boot;  bool ack_ret;
    int  hist_calls; uint32_t hist_since; uint32_t hist_max;
} s_stApp;

void task_com_apply_command(const cJSON *cmd_msg, cJSON *result_out)
{
    s_stApp.cmd_calls++;
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(cmd_msg, "command");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(cmd_msg, "target_state");
    snprintf(s_stApp.cmd_name, sizeof s_stApp.cmd_name, "%s", cJSON_IsString(c) ? c->valuestring : "");
    snprintf(s_stApp.cmd_target, sizeof s_stApp.cmd_target, "%s", cJSON_IsString(t) ? t->valuestring : "");
    cJSON_AddStringToObject(result_out, "status", "applied");
}
void task_com_apply_dp_write(const cJSON *dp, cJSON *result_out)
{
    s_stApp.wr_calls++;
    s_stApp.wr_dp_null = (dp == NULL);
    s_stApp.wr_dp[0] = '\0';
    if (dp) {
        char *p = cJSON_PrintUnformatted(dp);
        snprintf(s_stApp.wr_dp, sizeof s_stApp.wr_dp, "%s", p ? p : "");
        free(p);
    }
    cJSON_AddStringToObject(result_out, "status", dp ? "applied" : "rejected");
}
void task_com_fill_log_batch(cJSON *body_out, uint32_t since_seq, uint8_t min_level,
                             uint16_t max_records, bool prev_boot, void *user)
{
    (void)user;
    s_stApp.log_calls++;
    s_stApp.log_since = since_seq; s_stApp.log_lvl = min_level;
    s_stApp.log_max = max_records; s_stApp.log_prev = prev_boot;
    cJSON_AddNumberToObject(body_out, "boot_id", 4711);
    cJSON_AddArrayToObject(body_out, "records");
}
bool task_com_log_ack_prev(uint32_t boot_id, void *user)
{
    (void)user;
    s_stApp.ack_calls++; s_stApp.ack_boot = boot_id;
    return s_stApp.ack_ret;
}
void task_com_fill_history_batch(cJSON *body_out, uint32_t since_seq, uint32_t max_samples,
                                 void *user)
{
    (void)user;
    s_stApp.hist_calls++; s_stApp.hist_since = since_seq; s_stApp.hist_max = max_samples;
    cJSON_AddArrayToObject(body_out, "samples");
}

/* ---- maintenance-client helpers ------------------------------------------- */

static const char *SNONCE = "9f3aK2pL0xQ7sV4nB1dC8g==";
static local_session_t s_stSess;
static long s_slSeq;                     /* s2c auth sequence of the client */

static void tx_clear(void) { s_acTx[0] = '\0'; s_slTxCount = 0; }

/* String member `key` of the last sent frame ("" when absent). */
static const char *tx_str(const char *key)
{
    static char s_acBuf[4][128];
    static int s_slIdx;
    char *out = s_acBuf[s_slIdx++ & 3];
    cJSON *m = cJSON_Parse(s_acTx);
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, key);
    snprintf(out, 128, "%s", cJSON_IsString(it) ? it->valuestring : "");
    cJSON_Delete(m);
    return out;
}
static bool tx_is(const char *type) { return s_slTxCount > 0 && !strcmp(tx_str("type"), type); }

/* errors{"_"} of a dp_write_result. */
static const char *tx_write_err(void)
{
    static char s_acBuf[64];
    cJSON *m = cJSON_Parse(s_acTx);
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(m, "errors"), "_");
    snprintf(s_acBuf, sizeof s_acBuf, "%s", cJSON_IsString(e) ? e->valuestring : "");
    cJSON_Delete(m);
    return s_acBuf;
}

/* Build {"v":2,"type":..,"ts":..,"msg_id":..} + the members of `extra` (JSON
 * object text or NULL). seq > 0 signs it as the client (s2c) with `key`. */
static char *mk_keyed(const char *type, const char *msg_id, const char *extra, long seq,
                      const uint8_t *key, const char *kid)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "v", 2);
    cJSON_AddStringToObject(m, "type", type);
    cJSON_AddNumberToObject(m, "ts", 1767225600000.0);
    if (msg_id) cJSON_AddStringToObject(m, "msg_id", msg_id);
    if (extra) {
        cJSON *x = cJSON_Parse(extra);
        for (cJSON *c = x ? x->child : NULL; c; c = c->next)
            cJSON_AddItemToObject(m, c->string, cJSON_Duplicate(c, true));
        cJSON_Delete(x);
    }
    if (seq > 0)
        fp_auth_message_sign(m, key, 32, kid, seq, "s2c", s_stFc.device_id, SNONCE,
                             s_stSess.protocol.client_nonce);
    char *json = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    return json;
}
static char *mk(const char *type, const char *msg_id, const char *extra, long seq)
{
    return mk_keyed(type, msg_id, extra, seq, s_stFc.hmac_key, s_stFc.hmac_kid);
}
/* Send a frame built by mk() and free it. */
static void feed(char *json)
{
    local_protocol_on_frame(&s_stSess, json);
    free(json);
}
/* Signed request with the next sequence number. */
static void feed_signed(const char *type, const char *msg_id, const char *extra)
{
    feed(mk(type, msg_id, extra, ++s_slSeq));
}

/* A connection as local_server.c hands it over (slot claimed, CONNECTED). */
static void connect_slot(void)
{
    memset(&s_stSess, 0, offsetof(local_session_t, protocol));
    s_stSess.active = true;
    s_stSess.connection_id++;
    s_stSess.sockfd = 54;
    s_stSess.state = LOCAL_SESSION_CONNECTED;
    s_slSeq = 0;
    s_slCloseCalls = 0;
    tx_clear();
    local_protocol_on_open(&s_stSess);
}
static void send_hello_ack(void)
{
    char ac[512];
    snprintf(ac, sizeof ac,
             "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"in_reply_to\":\"hello-1\","
             "\"accepted\":true,\"auth_required\":true,\"auth_scheme\":\"hmac-sha256\","
             "\"auth_scope\":\"control\",\"auth_kid\":\"%s\",\"server_nonce\":\"%s\"}",
             s_stFc.hmac_kid, SNONCE);
    local_protocol_on_frame(&s_stSess, ac);
}
static void send_ota_none(void)
{
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"ota_none\",\"ts\":1,\"in_reply_to\":\"chk-1\"}");
}
static void establish(void)
{
    connect_slot();
    send_hello_ack();
    send_ota_none();
    tx_clear();
    memset(&s_stApp, 0, sizeof s_stApp);
}

/* ---- tests ------------------------------------------------------------------- */

static void test_open_and_hello(void)
{
    s_stSess.json_strikes = 2;           /* stale value from a previous connection */
    connect_slot();
    TCHECK(tx_is("hello"), "open: the device sends hello first");
    TCHECK(!strcmp(tx_str("device_id"), "esp32-a1b2c3d4e5f6"), "hello: device_id from factory_config");
    TCHECK(!strcmp(tx_str("serial"), "000001C0C01FA82A"), "hello: serial as 16 upper-case hex digits");
    TCHECK(!strcmp(tx_str("fw_version"), "9.8.7-host"), "hello: fw_version from the app descriptor");
    TCHECK(!strcmp(tx_str("hw_rev"), "rev-1.1"), "hello: hw_rev");
    TCHECK(!strcmp(tx_str("msg_id"), "hello-1"), "hello: msg_id");
    TCHECK(strlen(tx_str("client_nonce")) >= 20 &&
           !strcmp(tx_str("client_nonce"), s_stSess.protocol.client_nonce),
           "hello: fresh client nonce, the one the session keeps");
    cJSON *m = cJSON_Parse(s_acTx);
    const cJSON *kids = cJSON_GetObjectItemCaseSensitive(m, "auth_kids");
    TCHECK(cJSON_GetArraySize(kids) == 1 &&
           !strcmp(cJSON_GetArrayItem(kids, 0)->valuestring, "7"), "hello: offers the factory key id");
    TCHECK(!cJSON_HasObjectItem(m, "auth"), "hello: unsigned");
    cJSON_Delete(m);
    TCHECK(strstr(s_acTx, "cloud-bearer") == NULL, "hello: the cloud bearer token is not sent locally");
    TCHECK(strstr(s_acTx, "000102030405") == NULL, "hello: no key material on the wire");
    TCHECK(s_stSess.json_strikes == 0, "open: JSON strike counter cleared");
    TCHECK(s_stSess.state == LOCAL_SESSION_CONNECTED && !fp_session_negotiated(&s_stSess.protocol) &&
           !fp_session_running(&s_stSess.protocol), "open: CONNECTED, neither negotiated nor running");
    TCHECK(s_slCloseCalls == 0, "open: no close requested");

    /* Isolation contract: the local config must not reach cloud-only logic. */
    const fp_config_t *cfg = s_stSess.protocol.cfg;
    TCHECK(cfg->on_ready == NULL && cfg->on_session_lost == NULL && cfg->on_alive == NULL,
           "config: no cloud session events / watchdog feed");
    TCHECK(cfg->on_ota == NULL && cfg->fill_changes == NULL && cfg->fault_active == NULL,
           "config: no OTA, no on-change reports from a local session");
    TCHECK(cfg->heartbeat_s == 0 && cfg->report_s == 0, "config: no periodic frames");
    TCHECK(cfg->bearer_token && cfg->bearer_token[0] == '\0', "config: empty bearer");
    TCHECK(cfg->auth_key == s_stFc.hmac_key && cfg->auth_key_len == 32 &&
           !strcmp(cfg->auth_kid, "7"), "config: same HMAC key/kid as the cloud identity");
    TCHECK(cfg->on_command && cfg->on_dp_write && cfg->fill_log_batch && cfg->on_log_ack_prev &&
           cfg->fill_history_batch && cfg->fill_snapshot, "config: control callbacks wired");

    /* hello cannot be sent (server stopping, out of memory): close the session. */
    s_bSendOk = false;
    connect_slot();
    TCHECK(s_slCloseCalls == 1 && s_pstCloseArg == &s_stSess, "open: failed hello closes the session");
    s_bSendOk = true;
}

static void test_handshake(void)
{
    connect_slot();
    tx_clear();

    /* hello_ack refused / incomplete: stays un-negotiated, no proof is sent. */
    local_protocol_on_frame(&s_stSess,
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":false,\"reason\":\"nope\"}");
    TCHECK(!fp_session_negotiated(&s_stSess.protocol) && s_slTxCount == 0, "hello_ack accepted=false ignored");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":true,\"auth_kid\":\"7\"}");
    TCHECK(!fp_session_negotiated(&s_stSess.protocol) && s_slTxCount == 0, "hello_ack without server_nonce ignored");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":\"true\",\"auth_kid\":\"7\","
        "\"server_nonce\":\"x\"}");
    TCHECK(!fp_session_negotiated(&s_stSess.protocol), "hello_ack accepted as a string is not 'true'");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":true,\"auth_kid\":7,"
        "\"server_nonce\":123}");
    TCHECK(!fp_session_negotiated(&s_stSess.protocol), "hello_ack with numeric nonce/kid ignored");
    TCHECK(s_stSess.json_strikes == 0, "well-formed but useless frames are no JSON strikes");

    send_hello_ack();
    TCHECK(fp_session_negotiated(&s_stSess.protocol), "hello_ack accepted -> negotiated");
    TCHECK(tx_is("ota_check") && !strcmp(tx_str("msg_id"), "chk-1"), "device answers with ota_check");
    TCHECK(!strcmp(tx_str("current_version"), "9.8.7-host"), "ota_check: current_version");
    cJSON *m = cJSON_Parse(s_acTx);
    const char *reason = "";
    int ok = fp_auth_message_verify(m, s_stFc.hmac_key, 32, "7", "c2s", s_stFc.device_id, SNONCE,
                                    s_stSess.protocol.client_nonce, &reason);
    TCHECK(ok == 1, "ota_check carries a valid session proof (%s)", reason);
    uint8_t aucOther[32] = { 0xFF };
    TCHECK(fp_auth_message_verify(m, aucOther, 32, "7", "c2s", s_stFc.device_id, SNONCE,
                                  s_stSess.protocol.client_nonce, &reason) == 0,
           "the proof does not verify with another key");
    cJSON_Delete(m);
    TCHECK(s_stSess.state == LOCAL_SESSION_CONNECTED && !fp_session_running(&s_stSess.protocol),
           "negotiated is not yet running");

    /* Control before ota_none: silently ignored, even when correctly signed. */
    tx_clear();
    memset(&s_stApp, 0, sizeof s_stApp);
    feed(mk("command", "c-early", "{\"command\":\"set_state\",\"target_state\":\"On\"}", 1));
    feed(mk("dp_write", "w-early", "{\"dp\":{\"Fon_Max_Pressure\":9}}", 2));
    feed(mk("log_read", "l-early", NULL, 3));
    feed(mk("history_read", "h-early", NULL, 4));
    feed(mk("log_ack_prev", "a-early", "{\"boot_id\":1}", 5));
    TCHECK(s_stApp.cmd_calls == 0 && s_stApp.wr_calls == 0 && s_stApp.log_calls == 0 &&
           s_stApp.hist_calls == 0 && s_stApp.ack_calls == 0,
           "signed control before ota_none never reaches the application");
    TCHECK(s_slTxCount == 0, "and gets no reply");

    send_ota_none();
    TCHECK(fp_session_running(&s_stSess.protocol) && s_stSess.state == LOCAL_SESSION_RUNNING,
           "ota_none -> session RUNNING");
    TCHECK(strstr(g_stub.log_last, "local session running") != NULL, "promotion is logged");

    /* The early frames used seq 1..5 but were dropped BEFORE verification, so
     * the replay window is still at 0 and seq 1 is accepted now. */
    feed(mk("command", "c-1", "{\"command\":\"restart\"}", 1));
    TCHECK(s_stApp.cmd_calls == 1 && !strcmp(tx_str("status"), "applied"),
           "dropped early frames did not consume sequence numbers");
}

static void test_command_auth(void)
{
    establish();

    feed_signed("command", "cmd-1", "{\"command\":\"set_state\",\"target_state\":\"Auto\"}");
    TCHECK(s_stApp.cmd_calls == 1 && !strcmp(s_stApp.cmd_name, "set_state") &&
           !strcmp(s_stApp.cmd_target, "Auto"), "signed command reaches task_com_apply_command");
    TCHECK(tx_is("command_result") && !strcmp(tx_str("status"), "applied") &&
           !strcmp(tx_str("in_reply_to"), "cmd-1") && !strcmp(tx_str("command"), "set_state"),
           "command_result: applied, correlated, command echoed");

    /* unsigned */
    feed(mk("command", "cmd-2", "{\"command\":\"reboot\"}", 0));
    TCHECK(s_stApp.cmd_calls == 1, "unsigned command is not executed");
    TCHECK(tx_is("command_result") && !strcmp(tx_str("status"), "rejected") &&
           !strcmp(tx_str("error"), "auth_failed") && !strcmp(tx_str("in_reply_to"), "cmd-2"),
           "unsigned command: rejected / auth_failed");

    /* wrong key, right kid */
    uint8_t aucWrong[32];
    memcpy(aucWrong, s_stFc.hmac_key, 32);
    aucWrong[31] ^= 0x01;
    feed(mk_keyed("command", "cmd-3", "{\"command\":\"reboot\"}", 50, aucWrong, "7"));
    TCHECK(s_stApp.cmd_calls == 1 && !strcmp(tx_str("error"), "auth_failed"), "wrong key (1 bit off): rejected");

    /* right key, wrong kid */
    feed(mk_keyed("command", "cmd-4", "{\"command\":\"reboot\"}", 51, s_stFc.hmac_key, "8"));
    TCHECK(s_stApp.cmd_calls == 1 && !strcmp(tx_str("error"), "auth_failed"), "foreign key id: rejected");

    /* A failed verification must not advance the replay window: seq 2 still works. */
    feed_signed("command", "cmd-5", "{\"command\":\"restart\"}");
    TCHECK(s_stApp.cmd_calls == 2 && !strcmp(tx_str("status"), "applied"),
           "forged frames with high seq do not lock the legitimate client out");

    /* replay: the identical frame twice */
    char *json = mk("command", "cmd-6", "{\"command\":\"set_state\",\"target_state\":\"On\"}", ++s_slSeq);
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(s_stApp.cmd_calls == 3, "fresh frame executed");
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(s_stApp.cmd_calls == 3 && !strcmp(tx_str("error"), "auth_failed"), "replayed frame rejected");
    free(json);

    /* older sequence number, validly signed */
    feed(mk("command", "cmd-7", "{\"command\":\"restart\"}", 1));
    TCHECK(s_stApp.cmd_calls == 3 && !strcmp(tx_str("status"), "rejected"), "stale sequence rejected");

    /* gaps are fine */
    s_slSeq = 1000;
    feed_signed("command", "cmd-8", "{\"command\":\"restart\"}");
    TCHECK(s_stApp.cmd_calls == 4, "sequence gaps accepted");

    /* body tampered after signing */
    json = mk("command", "cmd-9", "{\"command\":\"set_state\",\"target_state\":\"Off\"}", ++s_slSeq);
    char *p = strstr(json, "\"Off\"");
    if (p) memcpy(p, "\"On\" ", 5);
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(p && s_stApp.cmd_calls == 4 && !strcmp(tx_str("error"), "auth_failed"),
           "payload modified after signing: rejected");
    free(json);

    /* sequence number tampered after signing */
    json = mk("command", "cmd-10", "{\"command\":\"restart\"}", 2000);
    p = strstr(json, "\"seq\":2000");
    if (p) memcpy(p, "\"seq\":2001", 10);
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(p && s_stApp.cmd_calls == 4, "sequence modified after signing: rejected");
    free(json);

    /* A frame signed for ANOTHER connection (different client nonce). */
    char acSaved[sizeof s_stSess.protocol.client_nonce];
    memcpy(acSaved, s_stSess.protocol.client_nonce, sizeof acSaved);
    snprintf(s_stSess.protocol.client_nonce, sizeof acSaved, "%s", "AAAAAAAAAAAAAAAAAAAAAA==");
    json = mk("command", "cmd-11", "{\"command\":\"restart\"}", 3000);
    memcpy(s_stSess.protocol.client_nonce, acSaved, sizeof acSaved);
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(s_stApp.cmd_calls == 4 && !strcmp(tx_str("error"), "auth_failed"),
           "frame recorded on another connection: rejected (nonce binding)");
    free(json);

    /* malformed auth blocks */
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m1\",\"command\":\"reboot\",\"auth\":\"yes\"}");
    TCHECK(s_stApp.cmd_calls == 4 && !strcmp(tx_str("error"), "auth_failed"), "auth as string: rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m2\",\"command\":\"reboot\","
        "\"auth\":{\"kid\":\"7\",\"seq\":\"9999\",\"mac\":\"AAAA\"}}");
    TCHECK(s_stApp.cmd_calls == 4, "auth.seq as string: rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m3\",\"command\":\"reboot\","
        "\"auth\":{\"kid\":\"7\",\"seq\":9999,\"mac\":12345}}");
    TCHECK(s_stApp.cmd_calls == 4, "auth.mac as number: rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m4\",\"command\":\"reboot\","
        "\"auth\":{\"kid\":\"7\",\"seq\":9999,\"mac\":\"\"}}");
    TCHECK(s_stApp.cmd_calls == 4, "empty mac: rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m5\",\"command\":\"reboot\",\"auth\":{}}");
    TCHECK(s_stApp.cmd_calls == 4, "empty auth object: rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"msg_id\":\"m6\",\"command\":\"reboot\",\"auth\":null}");
    TCHECK(s_stApp.cmd_calls == 4, "auth null: rejected");

    /* command without msg_id / command fields: answered, not crashed */
    tx_clear();
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"command\"}");
    TCHECK(tx_is("command_result") && !strcmp(tx_str("status"), "rejected") &&
           !strcmp(tx_str("command"), "") && !strcmp(tx_str("in_reply_to"), ""),
           "bare command: rejected, empty echo, no in_reply_to");
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"command\",\"msg_id\":77,\"command\":[1,2]}");
    TCHECK(tx_is("command_result") && s_stApp.cmd_calls == 4, "command with wrongly typed fields: rejected");

    TCHECK(s_stSess.json_strikes == 0 && s_slCloseCalls == 0,
           "authentication failures are no JSON strikes and do not close the session");
    TCHECK(s_stSess.state == LOCAL_SESSION_RUNNING, "session still RUNNING");
}

static void test_dp_write(void)
{
    establish();

    feed_signed("dp_write", "w-1", "{\"dp\":{\"Fon_Max_Pressure\":3.2,\"Network_Save\":1}}");
    TCHECK(s_stApp.wr_calls == 1 && !s_stApp.wr_dp_null &&
           strstr(s_stApp.wr_dp, "\"Fon_Max_Pressure\":3.2") && strstr(s_stApp.wr_dp, "\"Network_Save\":1"),
           "signed dp_write: the dp object reaches task_com_apply_dp_write");
    TCHECK(tx_is("dp_write_result") && !strcmp(tx_str("status"), "applied") &&
           !strcmp(tx_str("in_reply_to"), "w-1"), "dp_write_result: applied, correlated");

    feed(mk("dp_write", "w-2", "{\"dp\":{\"Network_SSID\":\"evil\",\"Network_Save\":2}}", 0));
    TCHECK(s_stApp.wr_calls == 1, "unsigned dp_write is not applied");
    TCHECK(tx_is("dp_write_result") && !strcmp(tx_str("status"), "rejected") &&
           !strcmp(tx_write_err(), "auth_failed") && !strcmp(tx_str("in_reply_to"), "w-2"),
           "unsigned dp_write: rejected, errors._ = auth_failed");

    char *json = mk("dp_write", "w-3", "{\"dp\":{\"Fon_Max_Pressure\":3.2}}", ++s_slSeq);
    local_protocol_on_frame(&s_stSess, json);
    local_protocol_on_frame(&s_stSess, json);
    TCHECK(s_stApp.wr_calls == 2 && !strcmp(tx_write_err(), "auth_failed"), "replayed dp_write rejected");
    free(json);

    /* Signed but without "dp": the application callback gets NULL and decides. */
    feed_signed("dp_write", "w-4", NULL);
    TCHECK(s_stApp.wr_calls == 3 && s_stApp.wr_dp_null, "signed dp_write without dp: callback sees NULL");
    TCHECK(!strcmp(tx_str("status"), "rejected"), "and its rejection is forwarded");

    feed_signed("dp_write", "w-5", "{\"dp\":\"not an object\"}");
    TCHECK(s_stApp.wr_calls == 4 && !strcmp(s_stApp.wr_dp, "\"not an object\""),
           "non-object dp is passed through unchanged (validated by task_com)");
}

static void test_log_and_history(void)
{
    establish();

    feed_signed("log_read", "l-1", "{\"since_seq\":41,\"min_level\":2,\"max_records\":10}");
    TCHECK(s_stApp.log_calls == 1 && s_stApp.log_since == 41 && s_stApp.log_lvl == 2 &&
           s_stApp.log_max == 10 && !s_stApp.log_prev, "log_read: parameters forwarded");
    TCHECK(tx_is("log_batch") && !strcmp(tx_str("in_reply_to"), "l-1"), "log_batch reply correlated");

    feed_signed("log_read", "l-2", NULL);
    TCHECK(s_stApp.log_since == 0 && s_stApp.log_lvl == 0 && s_stApp.log_max == FP_LOG_BATCH_DEFAULT_RECORDS,
           "log_read defaults: since 0, all levels, %d records", FP_LOG_BATCH_DEFAULT_RECORDS);

    feed_signed("log_read", "l-3", "{\"max_records\":5000}");
    TCHECK(s_stApp.log_max == FP_LOG_BATCH_MAX_RECORDS, "log_read: max_records clamped to %d",
           FP_LOG_BATCH_MAX_RECORDS);

    feed_signed("log_read_prev", "l-4", "{\"since_seq\":7}");
    TCHECK(s_stApp.log_calls == 4 && s_stApp.log_prev && s_stApp.log_since == 7,
           "log_read_prev selects the previous-boot slot");

    tx_clear();
    feed(mk("log_read", "l-5", NULL, 0));
    feed(mk("log_read_prev", "l-6", NULL, 0));
    TCHECK(s_stApp.log_calls == 4 && s_slTxCount == 0, "unsigned log_read / log_read_prev: dropped, no reply");

    feed_signed("history_read", "h-1", "{\"since_seq\":99,\"max_samples\":30}");
    TCHECK(s_stApp.hist_calls == 1 && s_stApp.hist_since == 99 && s_stApp.hist_max == 30,
           "history_read: parameters forwarded");
    TCHECK(tx_is("history_batch") && !strcmp(tx_str("in_reply_to"), "h-1"), "history_batch reply correlated");
    feed_signed("history_read", "h-2", NULL);
    TCHECK(s_stApp.hist_max == FP_HISTORY_DEFAULT_SAMPLES, "history_read default: %d samples",
           FP_HISTORY_DEFAULT_SAMPLES);
    feed_signed("history_read", "h-3", "{\"max_samples\":100000}");
    TCHECK(s_stApp.hist_max == FP_HISTORY_MAX_SAMPLES, "history_read: max_samples clamped to %d",
           FP_HISTORY_MAX_SAMPLES);
    tx_clear();
    feed(mk("history_read", "h-4", NULL, 0));
    TCHECK(s_stApp.hist_calls == 3 && s_slTxCount == 0, "unsigned history_read: dropped, no reply");

    s_stApp.ack_ret = true;
    feed_signed("log_ack_prev", "a-1", "{\"boot_id\":305419896}");
    TCHECK(s_stApp.ack_calls == 1 && s_stApp.ack_boot == 305419896u, "log_ack_prev: boot_id forwarded");
    TCHECK(tx_is("log_ack_result") && strstr(s_acTx, "\"ok\":true"), "log_ack_result ok=true");
    s_stApp.ack_ret = false;
    feed_signed("log_ack_prev", "a-2", "{\"boot_id\":1}");
    TCHECK(strstr(s_acTx, "\"ok\":false") != NULL, "log_ack_result ok=false when the slot does not match");
    tx_clear();
    feed(mk("log_ack_prev", "a-3", "{\"boot_id\":305419896}", 0));
    TCHECK(s_stApp.ack_calls == 2 && s_slTxCount == 0, "unsigned log_ack_prev: dropped");
}

static void test_dp_read(void)
{
    establish();

    /* Named read: only the requested, known points. */
    DP_REF(Net_Link_Score) = 77;
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"dp_read\",\"msg_id\":\"r-1\",\"names\":[\"Net_Link_Score\",\"No_Such_Point\"]}");
    TCHECK(tx_is("dp_report") && !strcmp(tx_str("in_reply_to"), "r-1"), "dp_read answered with dp_report");
    cJSON *m = cJSON_Parse(s_acTx);
    const cJSON *dp = cJSON_GetObjectItemCaseSensitive(m, "dp");
    TCHECK(cJSON_GetArraySize(dp) == 1 &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(dp, "Net_Link_Score")) == 77,
           "named dp_read: exactly the known requested point");
    cJSON_Delete(m);

    /* Full snapshot must NOT reset the cloud's on-change baseline. */
    DP_REF(Fon_Relay_Output) = 0;
    cJSON *tmp = cJSON_CreateObject();
    dp_report_full(tmp);                 /* cloud report: baseline = relay off */
    cJSON_Delete(tmp);
    DP_REF(Fon_Relay_Output) = 1;        /* change the cloud has not seen yet */
    DP_REF(Net_Link_Score) = 12;
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"dp_read\",\"msg_id\":\"r-2\"}");
    m = cJSON_Parse(s_acTx);
    dp = cJSON_GetObjectItemCaseSensitive(m, "dp");
    TCHECK(cJSON_GetArraySize(dp) > 10 &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(dp, "Net_Link_Score")) == 12 &&
           cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dp, "Fon_Relay_Output")),
           "full dp_read: complete snapshot with live values");
    cJSON_Delete(m);
    tmp = cJSON_CreateObject();
    int n = dp_report_changes(tmp);
    TCHECK(n >= 1 && cJSON_HasObjectItem(tmp, "Fon_Relay_Output"),
           "local full snapshot left the cloud on-change baseline untouched");
    cJSON_Delete(tmp);

    /* Variants of "names" that mean: full snapshot. */
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"dp_read\",\"names\":[]}");
    m = cJSON_Parse(s_acTx);
    TCHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(m, "dp")) > 10, "names:[] -> full snapshot");
    cJSON_Delete(m);
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"dp_read\",\"names\":\"Net_Link_Score\"}");
    m = cJSON_Parse(s_acTx);
    TCHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(m, "dp")) > 10,
           "names as a string -> full snapshot, not a crash");
    cJSON_Delete(m);
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"dp_read\",\"names\":[1,null,{\"a\":1},[\"x\"]]}");
    m = cJSON_Parse(s_acTx);
    TCHECK(tx_is("dp_report") && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(m, "dp")) == 0,
           "names with non-string entries: empty report, no crash");
    cJSON_Delete(m);

    /* dp_read is unsigned by protocol and is served right after connect —
     * before hello_ack. Access control for reads is the mTLS client cert. */
    connect_slot();
    tx_clear();
    local_protocol_on_frame(&s_stSess, "{\"v\":2,\"type\":\"dp_read\",\"names\":[\"Net_Link_Score\"]}");
    TCHECK(tx_is("dp_report"), "dp_read is served before the handshake completed (documented behaviour)");
    TCHECK(strstr(s_acTx, "Network_Password") == NULL, "a named read returns nothing else");
}

static void test_malformed_json(void)
{
    establish();
    static const char *const apstrBad[] = {
        "", " ", "{", "}", "{\"type\":", "{\"type\":\"command\"", "{'type':'command'}",
        "{\"type\":\"command\",}", "nul", "\x01\x02\x03", "{\"a\":\"\\u12\"}", "[1,2",
    };
    for (size_t i = 0; i < sizeof apstrBad / sizeof apstrBad[0]; i++) {
        establish();
        local_protocol_on_frame(&s_stSess, apstrBad[i]);
        TCHECK(s_stSess.json_strikes == 1 && s_slCloseCalls == 0 && s_slTxCount == 0,
               "invalid JSON #%u: one strike, no reply, session kept", (unsigned)i);
    }

    /* Strike budget: the third invalid frame closes. Valid frames in between
     * do not reset the counter. */
    establish();
    local_protocol_on_frame(&s_stSess, "{");
    feed_signed("command", "ok-1", "{\"command\":\"restart\"}");
    local_protocol_on_frame(&s_stSess, "{");
    feed_signed("command", "ok-2", "{\"command\":\"restart\"}");
    TCHECK(s_stSess.json_strikes == 2 && s_slCloseCalls == 0 && s_stApp.cmd_calls == 2,
           "two strikes: still served");
    local_protocol_on_frame(&s_stSess, "{");
    TCHECK(s_stSess.json_strikes == 3 && s_slCloseCalls == 1 && s_pstCloseArg == &s_stSess,
           "third strike: session closed");

    /* Strikes before the handshake count as well, and the closing frame must
     * not promote the slot. */
    connect_slot();
    send_hello_ack();
    s_stSess.protocol.running = true;    /* worst case: would be promoted */
    s_stSess.json_strikes = 2;
    local_protocol_on_frame(&s_stSess, "garbage");
    TCHECK(s_slCloseCalls == 1 && s_stSess.state == LOCAL_SESSION_CONNECTED,
           "closing strike returns before any state promotion");

    /* Nesting beyond cJSON's limit is a parse error (strike), not a stack overflow. */
    establish();
    static char s_acDeep[LOCAL_MAX_FRAME_SIZE];
    memset(s_acDeep, '[', sizeof s_acDeep - 1);
    s_acDeep[sizeof s_acDeep - 1] = '\0';
    local_protocol_on_frame(&s_stSess, s_acDeep);
    TCHECK(s_stSess.json_strikes == 1, "2047 nested '[' (largest frame): strike, no crash");

    /* Valid JSON that is not a message object: ignored without strike or reply. */
    establish();
    static const char *const apstrOdd[] = {
        "null", "true", "42", "\"command\"", "[]", "[{\"type\":\"command\"}]", "{}",
        "{\"type\":null}", "{\"type\":17}", "{\"type\":[\"command\"]}", "{\"type\":{\"a\":1}}",
        "{\"TYPE\":\"command\"}", "{\"type\":\"Command\"}", "{\"type\":\"\"}",
        "{\"type\":\"command \"}", "{\"type\":\"no_such_message\"}",
    };
    for (size_t i = 0; i < sizeof apstrOdd / sizeof apstrOdd[0]; i++)
        local_protocol_on_frame(&s_stSess, apstrOdd[i]);
    TCHECK(s_stSess.json_strikes == 0 && s_slTxCount == 0 && s_slCloseCalls == 0 &&
           s_stApp.cmd_calls == 0, "non-message JSON and unknown types: ignored, no strike, no reply");

    /* Device-direction messages sent by the client are ignored. */
    static const char *const apstrWrongDir[] = {
        "hello", "ota_check", "ota_status", "heartbeat", "dp_report", "dp_write_result",
        "command_result", "error_report", "device_alert", "log_batch", "log_ack_result",
        "history_batch", "protocol_mismatch",
    };
    for (size_t i = 0; i < sizeof apstrWrongDir / sizeof apstrWrongDir[0]; i++)
        feed(mk(apstrWrongDir[i], "x", "{\"dp\":{\"Fon_Max_Pressure\":1},\"command\":\"reboot\"}", ++s_slSeq));
    TCHECK(s_slTxCount == 0 && s_stApp.cmd_calls == 0 && s_stApp.wr_calls == 0 &&
           s_stSess.state == LOCAL_SESSION_RUNNING, "c2s message types from the client: ignored");

    /* Duplicate keys: cJSON resolves to the first one for lookup AND for the
     * MAC, so a signed frame with a smuggled second "command" is refused. */
    char *json = mk("command", "dup", "{\"command\":\"restart\"}", ++s_slSeq);
    size_t n = strlen(json);
    char *dup = malloc(n + 32);
    memcpy(dup, json, n - 1);
    strcpy(dup + n - 1, ",\"command\":\"reboot\"}");
    local_protocol_on_frame(&s_stSess, dup);
    TCHECK(s_stApp.cmd_calls == 0 && !strcmp(tx_str("status"), "rejected"),
           "frame extended with a duplicate key after signing: rejected");
    free(dup);
    free(json);

    /* Largest frame the transport accepts (2047 bytes of valid JSON). */
    establish();
    static char s_acBig[LOCAL_MAX_FRAME_SIZE];
    int len = snprintf(s_acBig, sizeof s_acBig, "{\"v\":2,\"type\":\"dp_read\",\"msg_id\":\"big\",\"pad\":\"");
    memset(s_acBig + len, 'x', sizeof s_acBig - 1 - (size_t)len - 2);
    strcpy(s_acBig + sizeof s_acBig - 3, "\"}");
    TCHECK(strlen(s_acBig) == LOCAL_MAX_FRAME_SIZE - 1, "test frame has the maximum length");
    local_protocol_on_frame(&s_stSess, s_acBig);
    TCHECK(tx_is("dp_report") && !strcmp(tx_str("in_reply_to"), "big"), "maximum-size frame handled");

    /* A 2 KiB msg_id is echoed, not truncated into something else or overrun. */
    establish();
    len = snprintf(s_acBig, sizeof s_acBig, "{\"v\":2,\"type\":\"command\",\"msg_id\":\"");
    memset(s_acBig + len, 'm', 1900);
    strcpy(s_acBig + len + 1900, "\"}");
    local_protocol_on_frame(&s_stSess, s_acBig);
    cJSON *m = cJSON_Parse(s_acTx);
    const cJSON *irt = cJSON_GetObjectItemCaseSensitive(m, "in_reply_to");
    TCHECK(cJSON_IsString(irt) && strlen(irt->valuestring) == 1900, "1900-char msg_id echoed intact");
    cJSON_Delete(m);
}

static void test_ota_and_running_gate(void)
{
    /* ota_available / ota_cancel: a local session has no OTA callback. */
    establish();
    feed_signed("ota_available", "o-1",
                "{\"target_version\":\"9.9.9\",\"url\":\"https://x/fw.bin\",\"sha256\":\"00\",\"size\":1}");
    feed_signed("ota_cancel", "o-2", NULL);
    feed(mk("ota_available", "o-3", "{\"url\":\"http://evil/fw.bin\"}", 0));
    TCHECK(s_slTxCount == 0 && s_slCloseCalls == 0 && s_stSess.state == LOCAL_SESSION_RUNNING,
           "ota_available / ota_cancel over the local link: ignored");

    /* ota_none straight after connect (no hello_ack): fp_session marks the
     * session running although nothing was negotiated. Control still needs a
     * MAC, and the MAC is bound to the nonces of THIS connection — so a peer
     * without the key gets nothing. Pin that property. */
    connect_slot();
    memset(&s_stApp, 0, sizeof s_stApp);
    send_ota_none();
    TCHECK(s_stSess.state == LOCAL_SESSION_RUNNING && !fp_session_negotiated(&s_stSess.protocol),
           "ota_none without hello_ack promotes the slot (running without negotiation)");
    feed(mk("command", "g-1", "{\"command\":\"reboot\"}", 0));
    TCHECK(s_stApp.cmd_calls == 0 && !strcmp(tx_str("error"), "auth_failed"),
           "un-negotiated running session: unsigned command still rejected");
    feed(mk("command", "g-2", "{\"command\":\"reboot\"}", 1));   /* signed for a server nonce never negotiated */
    TCHECK(s_stApp.cmd_calls == 0, "un-negotiated running session: command signed for another nonce rejected");
    feed(mk("dp_write", "g-3", "{\"dp\":{\"Network_Save\":2}}", 0));
    TCHECK(s_stApp.wr_calls == 0, "un-negotiated running session: unsigned dp_write rejected");
    local_protocol_on_frame(&s_stSess,
        "{\"v\":2,\"type\":\"command\",\"command\":\"reboot\",\"auth\":{\"kid\":\"\",\"seq\":1,\"mac\":\"\"}}");
    TCHECK(s_stApp.cmd_calls == 0, "un-negotiated running session: empty kid + empty mac rejected");
}

static void test_close_and_reconnect(void)
{
    establish();
    char acNonce1[sizeof s_stSess.protocol.client_nonce];
    memcpy(acNonce1, s_stSess.protocol.client_nonce, sizeof acNonce1);
    char *jsonOld = mk("command", "old", "{\"command\":\"restart\"}", 5);

    local_protocol_on_close(&s_stSess);
    TCHECK(strstr(g_stub.log_last, "local session closed") && strstr(g_stub.log_last, "running=1"),
           "close: diagnostics line with the final state");
    TCHECK(fp_session_running(&s_stSess.protocol), "close hook itself leaves the session untouched");
    fp_session_close(&s_stSess.protocol);        /* what session_cleanup does next */
    TCHECK(s_stSess.protocol.client_nonce[0] == '\0' && s_stSess.protocol.server_nonce[0] == '\0',
           "cleanup wipes the nonces");

    /* Next client on the same slot. */
    s_stSess.json_strikes = 2;
    connect_slot();
    TCHECK(tx_is("hello") && s_stSess.json_strikes == 0 && s_stSess.state == LOCAL_SESSION_CONNECTED,
           "reconnect: fresh hello, strikes cleared");
    TCHECK(strcmp(acNonce1, s_stSess.protocol.client_nonce) != 0, "reconnect: new client nonce");
    send_hello_ack();
    send_ota_none();
    memset(&s_stApp, 0, sizeof s_stApp);
    local_protocol_on_frame(&s_stSess, jsonOld);
    TCHECK(s_stApp.cmd_calls == 0 && !strcmp(tx_str("error"), "auth_failed"),
           "frame captured in the previous connection is useless in the new one");
    free(jsonOld);
    feed_signed("command", "new", "{\"command\":\"restart\"}");
    TCHECK(s_stApp.cmd_calls == 1, "new connection starts its own sequence at 1");
}

int main(void)
{
    stub_reset();
    dp_init(NULL);
    test_open_and_hello();
    test_handshake();
    test_command_auth();
    test_dp_write();
    test_log_and_history();
    test_dp_read();
    test_malformed_json();
    test_ota_and_running_gate();
    test_close_and_reconnect();
    return tcheck_summary("local_protocol");
}
