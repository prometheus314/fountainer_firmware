// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host test: behaviour under heap exhaustion. Every allocation made by
 * fp_auth / fp_envelope / fp_session (and by cJSON / mbedTLS underneath when
 * they are built from source) is made to fail in turn — once as a single
 * failure, once as "heap stays empty from here on". Required behaviour:
 *   - no crash,
 *   - a signature is either complete and correct or not attached at all,
 *   - a forged or tampered frame is never accepted and never executed,
 *   - helpers return either the full result or a clean failure.
 * The allocator is intercepted with the linker's --wrap option (see
 * run_host_tests.sh); with SAN=1 the sanitizers additionally check the error
 * paths for leaks and use-after-free. */
#include "fp_session.h"
#include "fp_auth.h"
#include "fp_envelope.h"
#include "fountain_msgs.h"
#include "fountain_proto.h"

#include "test_common.h"

int64_t fp_now_ms(void) { return 1718370040000LL; }   /* fixed clock for the test */

/* ---- failing allocator -------------------------------------------------------- */

static long g_countdown = -1;   /* allocations left until failure; -1 = disarmed   */
static bool g_sticky;           /* true: every allocation after the first fails too */
static bool g_tripped;          /* at least one failure was injected                */
static int  g_paused;           /* >0: injection suspended (test-side allocations)  */

/* alloc_should_fail — decide for one allocation request. */
static bool alloc_should_fail(void) {
    if (g_paused || g_countdown < 0) return false;
    if (g_countdown > 0) { g_countdown--; return false; }
    g_tripped = true;
    if (!g_sticky) g_countdown = -1;
    return true;
}

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t sz);
void *__real_realloc(void *p, size_t n);

/* __wrap_malloc/calloc/realloc/strdup — allocator entry points of the code
 * under test, routed here by the linker. */
void *__wrap_malloc(size_t n) { return alloc_should_fail() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t sz) {
    return alloc_should_fail() ? NULL : __real_calloc(n, sz);
}
void *__wrap_realloc(void *p, size_t n) {
    return alloc_should_fail() ? NULL : __real_realloc(p, n);
}
char *__wrap_strdup(const char *s) {
    if (alloc_should_fail()) return NULL;
    size_t n = strlen(s) + 1;
    char *d = __real_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

/* arm — fail the allocation with index n (0 = the very next one). */
static void arm(long n, bool sticky) { g_countdown = n; g_sticky = sticky; g_tripped = false; }
/* disarm — stop injecting; returns whether a failure was injected. */
static bool disarm(void) { g_countdown = -1; return g_tripped; }

#define SWEEP_LIMIT 200000L   /* safety stop for the sweeps (never reached) */

/* ---- fp_auth ---------------------------------------------------------------------- */

#define EXP_BH  "df69a908821ed289cbaf08d81b4ae7369a6099afb684e1925890053cd255e9e2"
#define EXP_MAC "QsNu1LP0C0yOt5Gvftvbzg=="
#define GOLDEN_BODY                                                          \
    "{\"v\":2,\"type\":\"command\",\"ts\":1718370040000,\"msg_id\":\"cmd-7\"," \
    "\"command\":\"set_state\",\"target_state\":\"On\"}"

/* golden_unsigned — the AUTH-CONTRACT.md command without auth block. */
static cJSON *golden_unsigned(void) { return cJSON_Parse(GOLDEN_BODY); }

/* golden_signed — the same message with its (correct) auth block, seq 1. */
static cJSON *golden_signed(void) {
    cJSON *m = golden_unsigned();
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID, T_SNONCE,
                         T_CNONCE);
    return m;
}

/* test_auth_sweeps — sign / verify / canon / hash / base64 under failures. */
static void test_auth_sweeps(void) {
    for (int sticky = 0; sticky <= 1; sticky++) {
        const char *mode = sticky ? "heap stays empty" : "single failure";
        printf("-- fp_auth, %s\n", mode);
        long n, runs = 0, bad = 0, failed_clean = 0;

        /* sign: complete+correct, or refused without attaching anything. */
        for (n = 0; n < SWEEP_LIMIT; n++) {
            cJSON *m = golden_unsigned();
            arm(n, sticky);
            bool ok = fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID,
                                           T_SNONCE, T_CNONCE);
            bool tripped = disarm();
            const cJSON *a = cJSON_GetObjectItemCaseSensitive(m, "auth");
            if (ok) {
                if (!a || strcmp(t_str(a, "mac"), EXP_MAC) != 0 ||
                    strcmp(t_str(a, "kid"), "1") != 0 || t_num(a, "seq", 0) != 1) bad++;
            } else {
                if (a || !tripped) bad++;
                failed_clean++;
            }
            cJSON_Delete(m);
            runs++;
            if (!tripped) break;
        }
        CHECK(n < SWEEP_LIMIT && runs > 5, "sign: sweep covered %ld allocation points", runs);
        CHECK(bad == 0, "sign: never a wrong or partial auth block (%ld bad)", bad);
        CHECK(failed_clean > 0, "sign: failures were actually injected");

        /* verify of a genuine message: 1 when nothing failed, otherwise 0 or 1. */
        cJSON *good = golden_signed();
        bad = 0; runs = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            const char *reason = NULL;
            arm(n, sticky);
            int v = fp_auth_message_verify(good, T_KEY, sizeof T_KEY, "1", "s2c", T_DID,
                                           T_SNONCE, T_CNONCE, &reason);
            bool tripped = disarm();
            if (v != 0 && v != 1) bad++;
            if (!tripped && v != 1) bad++;
            if (v == 0 && (!reason || strcmp(reason, "mac_mismatch") != 0)) bad++;
            runs++;
            if (!tripped) break;
        }
        CHECK(n < SWEEP_LIMIT && runs > 5, "verify(genuine): %ld allocation points", runs);
        CHECK(bad == 0, "verify(genuine): clean result at every point (%ld bad)", bad);

        /* verify of forgeries: never accepted, whatever fails. The all-zero and
         * the empty MAC are what an unset digest buffer could accidentally match. */
        static const char *forged_mac[] = {"AAAAAAAAAAAAAAAAAAAAAA==", "", "QsNu"};
        for (size_t f = 0; f < 3; f++) {
            cJSON *m = golden_signed();
            cJSON *a = cJSON_GetObjectItemCaseSensitive(m, "auth");
            cJSON_DeleteItemFromObjectCaseSensitive(a, "mac");
            cJSON_AddStringToObject(a, "mac", forged_mac[f]);
            long accepted = 0;
            for (n = 0; n < SWEEP_LIMIT; n++) {
                const char *reason = NULL;
                arm(n, sticky);
                accepted += fp_auth_message_verify(m, T_KEY, sizeof T_KEY, "1", "s2c",
                                                   T_DID, T_SNONCE, T_CNONCE, &reason);
                if (!disarm()) break;
            }
            CHECK(accepted == 0, "verify(forged mac \"%s\"): never accepted", forged_mac[f]);
            cJSON_Delete(m);
        }
        cJSON *tam = golden_signed();
        cJSON_DeleteItemFromObjectCaseSensitive(tam, "target_state");
        cJSON_AddStringToObject(tam, "target_state", "Off");
        long accepted = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            const char *reason = NULL;
            arm(n, sticky);
            accepted += fp_auth_message_verify(tam, T_KEY, sizeof T_KEY, "1", "s2c", T_DID,
                                               T_SNONCE, T_CNONCE, &reason);
            if (!disarm()) break;
        }
        CHECK(accepted == 0, "verify(tampered body, genuine mac): never accepted");
        cJSON_Delete(tam);

        /* canonical text: complete or NULL, never cut short. */
        cJSON *big = cJSON_CreateObject();
        char key[16];
        for (int i = 0; i < 60; i++) {
            snprintf(key, sizeof key, "key%02d", i);
            cJSON *o = cJSON_AddObjectToObject(big, key);
            cJSON_AddStringToObject(o, "s", "some text that makes the buffer grow");
            cJSON_AddNumberToObject(o, "n", i + 0.5);
        }
        char *ref = fp_auth_canon_build(big);
        CHECK(ref && strlen(ref) > 3000, "reference canonical text built");
        bad = 0; long nulls = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            arm(n, sticky);
            char *c = fp_auth_canon_build(big);
            bool tripped = disarm();
            if (c && strcmp(c, ref) != 0) bad++;
            if (!c) nulls++;
            if (!c && !tripped) bad++;
            free(c);
            if (!tripped) break;
        }
        CHECK(bad == 0 && nulls > 0, "canon: full text or NULL (%ld truncated)", bad);
        free(ref);
        cJSON_Delete(big);

        /* body hash: the right hash or the empty string. */
        bad = 0; nulls = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            char h[65];
            memset(h, 'Z', sizeof h);
            arm(n, sticky);
            fp_auth_body_hash_build(good, h);
            bool tripped = disarm();
            if (h[0] == '\0') nulls++;
            else if (memcmp(h, EXP_BH, 65) != 0) bad++;
            if (h[0] == '\0' && !tripped) bad++;
            if (!tripped) break;
        }
        CHECK(bad == 0 && nulls > 0, "body hash: correct or empty (%ld wrong)", bad);
        cJSON_Delete(good);

        /* base64: correct or NULL. */
        bad = 0; nulls = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            arm(n, sticky);
            char *e = fp_auth_base64_encode((const uint8_t *)"foobar", 6);
            bool tripped = disarm();
            if (e && strcmp(e, "Zm9vYmFy") != 0) bad++;
            if (!e) nulls++;
            free(e);
            if (!tripped) break;
        }
        CHECK(bad == 0 && nulls > 0, "base64: correct or NULL");
    }
}

/* ---- fp_envelope ------------------------------------------------------------------ */

/* test_envelope_sweep — the body is consumed on every path (the sanitizer build
 * reports a leak otherwise), the result is NULL or an object. */
static void test_envelope_sweep(void) {
    printf("-- fp_envelope\n");
    for (int sticky = 0; sticky <= 1; sticky++) {
        long n, runs = 0, bad = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            cJSON *body = cJSON_CreateObject();
            cJSON_AddNumberToObject(body, "seq", 1);
            cJSON *dp = cJSON_AddObjectToObject(body, "dp");
            cJSON_AddNumberToObject(dp, "P", 3.25);
            cJSON_AddStringToObject(body, "note", "x");
            arm(n, sticky);
            cJSON *m = fp_envelope_build(FP_MSG_DP_REPORT, body, T_SERIAL, "id", "req", 5);
            bool tripped = disarm();
            if (m && !cJSON_IsObject(m)) bad++;
            if (!m && !tripped) bad++;
            if (m && !tripped && cJSON_GetArraySize(m) != 9) bad++;
            cJSON_Delete(m);
            runs++;
            if (!tripped) break;
        }
        CHECK(n < SWEEP_LIMIT && runs > 5 && bad == 0,
              "envelope build (%s): %ld points, %ld bad",
              sticky ? "heap stays empty" : "single failure", runs, bad);
    }
}

/* ---- fp_session -------------------------------------------------------------------- */

#define N_FRAMES 15            /* frames of one failure-free session_script()  */
static int  g_frames;          /* frames that reached the transport            */
static int  g_cmd_genuine;     /* executed commands that were genuinely signed */
static int  g_cmd_forged;      /* executed commands that were NOT (must stay 0) */
static int  g_wr_genuine, g_wr_forged, g_ota_genuine, g_ota_forged;

/* tx — transport stub: count only. */
static bool tx(void *ctx, const char *json) { (void)ctx; (void)json; g_frames++; return true; }

/* genuine — the test marks authentic requests with a msg_id starting with "ok". */
static bool genuine(const cJSON *m) { return strncmp(t_str(m, "msg_id"), "ok", 2) == 0; }

/* Application stubs: tolerate NULL output objects, classify what was executed. */
static void a_snap(cJSON *dp, const cJSON *names, void *u) {
    (void)names; (void)u;
    cJSON_AddNumberToObject(dp, "Fon_Current_Pressure", 3.25);
}
static void a_cmd(const cJSON *m, cJSON *res, void *u) {
    (void)u;
    if (genuine(m)) g_cmd_genuine++; else g_cmd_forged++;
    cJSON_AddStringToObject(res, "status", "applied");
}
static void a_wr(const cJSON *dp, cJSON *res, void *u) {
    (void)u;
    if (t_num(dp, "Fon_Mode", 0) == 2) g_wr_genuine++; else g_wr_forged++;
    cJSON_AddStringToObject(res, "status", "applied");
}
static void a_ota(const cJSON *m, void *u) {
    (void)u;
    if (strcmp(t_str(m, "url"), "https://ota.example/a.bin") == 0) g_ota_genuine++;
    else g_ota_forged++;
}
static void a_log(cJSON *body, uint32_t since, uint8_t lvl, uint16_t max, bool prev,
                  void *u) {
    (void)since; (void)lvl; (void)max; (void)prev; (void)u;
    cJSON_AddArrayToObject(body, "records");
}
static void a_hist(cJSON *body, uint32_t since, uint32_t max, void *u) {
    (void)since; (void)max; (void)u;
    cJSON_AddArrayToObject(body, "samples");
}
static bool a_ack(uint32_t boot_id, void *u) { (void)boot_id; (void)u; return true; }
static int a_chg(cJSON *dp, void *u) { (void)u; cJSON_AddNumberToObject(dp, "C", 1); return 1; }

/* deliver_signed — the server signs (with injection suspended: that is the
 * peer's memory, not ours) and the device handles the frame under injection. */
static void deliver_signed(fp_session_t *s, const char *json, long seq) {
    g_paused++;
    cJSON *m = cJSON_Parse(json);
    fp_auth_message_sign(m, T_KEY, sizeof T_KEY, "1", seq, "s2c", T_DID, s->server_nonce,
                         s->client_nonce);
    char *txt = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    g_paused--;
    if (txt) fp_session_message_handle(s, txt);
    g_paused++;
    free(txt);
    g_paused--;
}

/* session_script — one complete connection with genuine and forged traffic. */
static void session_script(fp_session_t *s, const fp_config_t *cfg) {
    fp_session_init(s, cfg, tx, NULL);
    fp_session_reset(s);
    fp_session_hello_send(s);
    fp_session_message_handle(s,
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":true,"
        "\"supported_protocols\":[1,2],\"server_ts\":1,\"auth_scope\":\"control\","
        "\"auth_kid\":\"1\",\"server_nonce\":\"" T_SNONCE "\"}");
    deliver_signed(s, "{\"v\":2,\"type\":\"ota_available\",\"ts\":5,"
                      "\"target_version\":\"9\",\"url\":\"https://ota.example/a.bin\","
                      "\"size\":1,\"crc32\":1,\"sha256\":\"ab\",\"mandatory\":false}", 1);
    fp_session_message_handle(s, "{\"v\":2,\"type\":\"ota_none\",\"ts\":1}");
    fp_session_ota_failed_note(s);
    fp_session_heartbeat_send(s, 5);
    fp_session_dp_report_send(s, NULL);
    fp_session_dp_changes_send(s);
    deliver_signed(s, "{\"v\":2,\"type\":\"command\",\"ts\":5,\"msg_id\":\"ok-1\","
                      "\"command\":\"set_state\",\"target_state\":\"Auto\"}", 2);
    /* forged: unsigned, wrong MAC, replayed sequence number */
    fp_session_message_handle(s, "{\"v\":2,\"type\":\"command\",\"ts\":5,"
                                 "\"msg_id\":\"forged-1\",\"command\":\"restart\"}");
    fp_session_message_handle(s,
        "{\"v\":2,\"type\":\"command\",\"ts\":5,\"msg_id\":\"forged-2\","
        "\"command\":\"restart\",\"auth\":{\"kid\":\"1\",\"seq\":99,"
        "\"mac\":\"AAAAAAAAAAAAAAAAAAAAAA==\"}}");
    fp_session_message_handle(s,
        "{\"v\":2,\"type\":\"dp_write\",\"ts\":5,\"msg_id\":\"forged-3\","
        "\"dp\":{\"Fon_Mode\":7},\"auth\":{\"kid\":\"1\",\"seq\":98,\"mac\":\"\"}}");
    fp_session_message_handle(s,
        "{\"v\":2,\"type\":\"ota_available\",\"ts\":5,\"url\":\"https://evil.example/x\","
        "\"auth\":{\"kid\":\"1\",\"seq\":97,\"mac\":\"AAAAAAAAAAAAAAAAAAAAAA==\"}}");
    deliver_signed(s, "{\"v\":2,\"type\":\"dp_write\",\"ts\":5,\"msg_id\":\"ok-2\","
                      "\"dp\":{\"Fon_Mode\":2}}", 3);
    fp_session_message_handle(s, "{\"v\":2,\"type\":\"dp_read\",\"ts\":5,\"msg_id\":\"r\","
                                 "\"names\":[\"Fon_Current_Pressure\"]}");
    deliver_signed(s, "{\"v\":2,\"type\":\"log_read\",\"ts\":5,\"msg_id\":\"ok-3\"}", 4);
    deliver_signed(s, "{\"v\":2,\"type\":\"log_read_prev\",\"ts\":5,\"msg_id\":\"ok-4\"}", 5);
    deliver_signed(s, "{\"v\":2,\"type\":\"log_ack_prev\",\"ts\":5,\"msg_id\":\"ok-5\","
                      "\"boot_id\":3}", 6);
    deliver_signed(s, "{\"v\":2,\"type\":\"history_read\",\"ts\":5,\"msg_id\":\"ok-6\"}", 7);
    deliver_signed(s, "{\"v\":2,\"type\":\"ota_cancel\",\"ts\":5}", 8);
    fp_session_message_handle(s, "{\"type\":\"bogus\"}");
    fp_session_message_handle(s, "{broken");
    fp_session_close(s);
}

/* test_session_sweep — the whole connection script at every allocation point. */
static void test_session_sweep(void) {
    fp_config_t cfg = {0};
    cfg.device_id = T_DID; cfg.serial = T_SERIAL; cfg.auth_kid = "1";
    cfg.auth_key = T_KEY; cfg.auth_key_len = sizeof T_KEY;
    cfg.fw_version = "4.44.0"; cfg.hw_rev = "rev-c";
    cfg.fill_snapshot = a_snap; cfg.on_command = a_cmd; cfg.on_dp_write = a_wr;
    cfg.on_ota = a_ota; cfg.fill_log_batch = a_log; cfg.fill_history_batch = a_hist;
    cfg.on_log_ack_prev = a_ack; cfg.fill_changes = a_chg;

    /* Reference run without failures. */
    fp_session_t s;
    session_script(&s, &cfg);
    printf("-- fp_session, reference run: %d frames sent\n", g_frames);
    /* hello, ota_check, heartbeat, full report, on-change report, and one reply
     * each to: 1 genuine + 2 forged commands, 1 forged + 1 genuine dp_write,
     * dp_read, log_read, log_read_prev, log_ack_prev, history_read. */
    CHECK(g_frames == N_FRAMES, "reference: %d frames, got %d", N_FRAMES, g_frames);
    CHECK(g_cmd_genuine == 1 && g_wr_genuine == 1 && g_ota_genuine == 1,
          "reference: genuine requests executed once each");
    CHECK(g_cmd_forged + g_wr_forged + g_ota_forged == 0, "reference: no forgery executed");

    for (int sticky = 0; sticky <= 1; sticky++) {
        const char *mode = sticky ? "heap stays empty" : "single failure";
        long n, runs = 0, forged = 0, over = 0, max_frames = 0;
        for (n = 0; n < SWEEP_LIMIT; n++) {
            g_frames = g_cmd_genuine = g_cmd_forged = 0;
            g_wr_genuine = g_wr_forged = g_ota_genuine = g_ota_forged = 0;
            arm(n, sticky);
            session_script(&s, &cfg);
            bool tripped = disarm();
            forged += g_cmd_forged + g_wr_forged + g_ota_forged;
            over += (g_cmd_genuine > 1) + (g_wr_genuine > 1) + (g_ota_genuine > 1) +
                    (g_frames > N_FRAMES);
            if (g_frames > max_frames) max_frames = g_frames;
            runs++;
            if (!tripped) break;
        }
        printf("-- fp_session, %s: %ld allocation points\n", mode, runs);
        CHECK(n < SWEEP_LIMIT && runs > 100, "session (%s): sweep complete, %ld points",
              mode, runs);
        CHECK(forged == 0, "session (%s): no forged request executed (%ld)", mode, forged);
        CHECK(over == 0, "session (%s): nothing executed or sent twice (%ld)", mode, over);
        CHECK(max_frames == N_FRAMES && g_cmd_genuine == 1 && g_wr_genuine == 1 &&
              g_ota_genuine == 1 && g_frames == N_FRAMES,
              "session (%s): the final failure-free run is complete", mode);
        CHECK(!s.running && !s.negotiated && s.server_nonce[0] == 0 &&
              s.client_nonce[0] == 0, "session (%s): closed and wiped at the end", mode);
    }
}

int main(void) {
    test_auth_sweeps();
    test_envelope_sweep();
    test_session_sweep();
    return t_done("ALLOC FAILURE TEST");
}
