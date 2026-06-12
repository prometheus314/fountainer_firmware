// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_session.c — Fountain v2.2 client-side session state machine (pure logic).
 *
 * One fp_session_t represents ONE connection to a peer that plays the server
 * role: the cloud server (instance owned by fp_task.c, s_ctx.session) or a
 * local maintenance client (one instance per slot in local_session_t, driven
 * by src/network/local_server/local_protocol.c). The module knows nothing about
 * WebSockets or FreeRTOS: frames come in through fp_session_message_handle(),
 * frames go out through the injected fp_transport_send_t, and all application
 * behaviour is reached through the fp_config_t callbacks (task_com.c for the
 * cloud, local_protocol.c for the local server).
 *
 * Message flow per connection:
 *   hello (c2s) -> hello_ack (s2c, server_nonce/kid -> negotiated=true)
 *   -> ota_check (c2s, FIRST signed frame = session proof)
 *   -> ota_none (running=true, on_ready) | ota_available (verified -> on_ota)
 *   -> periodic heartbeat / dp_report (fp_task) and s2c requests (dp_read,
 *      dp_write, command, log_read*, history_read) answered synchronously.
 *
 * Locking: none inside; the owner serialises access (fp_task holds s_ctx.lock
 * around every call, local_server runs one session per httpd context).
 * Host-testable: test/host/test_session.c drives this file with a stub send.
 */
#include "fp_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fp_envelope.h"
#include "fp_log.h"
#include "fountain_msgs.h"

#if defined(ESP_PLATFORM)
#include "esp_random.h"
/* rand16 — fill 16 bytes with random data for the client nonce.
 *
 * Target build: hardware RNG via esp_fill_random (cryptographically usable).
 * Host build (tests): libc rand(), NOT secure — test-only by construction.
 * Called by: fp_session_hello_send
 * Related: fp_session_t.client_nonce (base64 of these bytes)
 */
static void rand16(uint8_t *b) { esp_fill_random(b, 16); }
#else
static void rand16(uint8_t *b) { for (int i = 0; i < 16; i++) b[i] = (uint8_t)rand(); }
#endif

/* Log tag for FP_LOGx (ESP_LOGx on target, printf on the host). */
static const char *TAG = "fp_session";

/* ----- Helpers ----------------------------------------------------------- */

/* str_of — return the string value of field k of message m, or NULL.
 *
 * NULL when the field is missing or not a string; the pointer stays valid as
 * long as m lives (no copy).
 * Called by: handle_hello_ack, handle_dp_read, handle_log_read, handle_history_read,
 *            handle_log_ack_prev, handle_command, handle_dp_write
 */
static const char *str_of(const cJSON *m, const char *k) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, k);
    return cJSON_IsString(it) ? it->valuestring : NULL;
}

/* num_of — numeric field k of message m, or dflt when missing / not a number.
 *
 * Called by: handle_log_read, handle_history_read, handle_log_ack_prev
 */
static double num_of(const cJSON *m, const char *k, double dflt) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, k);
    return cJSON_IsNumber(it) ? it->valuedouble : dflt;
}

/* array_add_str — append a string to a cJSON array without leaking on failure.
 *
 * cJSON_AddItemToArray does not free the item when it cannot attach it (array is
 * NULL after a failed allocation), so the usual one-liner
 * cJSON_AddItemToArray(arr, cJSON_CreateString(..)) leaks in exactly that case.
 * Called by: fp_session_hello_send (auth_schemes, auth_kids)
 */
static void array_add_str(cJSON *arr, const char *str) {
    cJSON *it = cJSON_CreateString(str);
    if (it && !cJSON_AddItemToArray(arr, it)) cJSON_Delete(it);
}

/* send_msg — serialise a complete message and hand it to the transport.
 *
 * Sends the finished message (takes over freeing it): msg is printed unformatted,
 * deleted, and the text is passed to s->send(s->send_ctx, json). The transport must
 * COPY the text (ws_send_adapter in fp_task.c strdup's it into the TX queue; the local
 * server copies it into a pool frame) because the buffer is freed on return.
 * Returns false on NULL msg, print failure, or transport refusal (queue full /
 * disconnected). Callers mostly ignore the result (fire-and-forget replies).
 * Called by: every *_send function and handler in this file
 * Calls: cJSON_PrintUnformatted, fp_transport_send_t (fp_task.c ws_send_adapter,
 *        local_protocol.c local_send_adapter)
 */
static bool send_msg(fp_session_t *s, cJSON *msg) {
    if (!msg) return false;
    char *json = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!json) return false;
    bool ok = s->send(s->send_ctx, json);
    free(json);
    return ok;
}

/* sign_c2s — attach the HMAC auth block to an outgoing c2s message.
 *
 * Signs an s2c/c2s message (for the c2s session proof): increments s->c2s_seq
 * (strictly increasing per connection, starts at 1 after reset) and lets fp_auth
 * build msg["auth"] = {kid, seq, mac} bound to device_id, server_nonce and
 * client_nonce. Only used for ota_check today — the one signed c2s frame that proves
 * the device owns the HMAC key for this session.
 * Called by: ota_check_send
 * Calls: fp_auth_message_sign
 * Related: fp_session_t.kid/server_nonce (from hello_ack), fp_config_t.auth_key
 */
static bool sign_c2s(fp_session_t *s, cJSON *msg) {
    return fp_auth_message_sign(msg, s->cfg->auth_key, s->cfg->auth_key_len,
                                s->kid, ++s->c2s_seq, "c2s",
                                s->cfg->device_id, s->server_nonce,
                                s->client_nonce);
}

/* verify_s2c — authenticate an incoming s2c control message.
 *
 * Verifies an incoming s2c control message (MAC + anti-replay): first the HMAC via
 * fp_auth_message_verify (kid must equal the negotiated kid, MAC over envelope +
 * body hash + both nonces), then the auth.seq must be strictly greater than the last
 * accepted one (fp_replay_check adopts it). Failures are logged with the reason and
 * the message is treated as unauthenticated (caller rejects/ignores it).
 * Called by: handle_log_read, handle_history_read, handle_log_ack_prev,
 *            handle_command, handle_dp_write, fp_session_message_handle
 *            (ota_available / ota_cancel)
 * Calls: fp_auth_message_verify, fp_replay_check
 * Related: fp_session_t.replay_s2c (reset per connection in fp_session_reset)
 */
static bool verify_s2c(fp_session_t *s, const cJSON *msg) {
    const char *reason = "?";
    if (!fp_auth_message_verify(msg, s->cfg->auth_key, s->cfg->auth_key_len,
                                s->kid, "s2c", s->cfg->device_id,
                                s->server_nonce, s->client_nonce, &reason)) {
        FP_LOGW(TAG, "auth verify failed: %s", reason);
        return false;
    }
    const cJSON *a = cJSON_GetObjectItemCaseSensitive(msg, "auth");
    const cJSON *seq = cJSON_GetObjectItemCaseSensitive(a, "seq");
    if (!fp_replay_check(&s->replay_s2c, (long)cJSON_GetNumberValue(seq))) {
        FP_LOGW(TAG, "Replay erkannt (seq)");
        return false;
    }
    return true;
}

/* ----- Lifecycle ----------------------------------------------------- */

/* fp_session_init — zero a session object and bind config + transport.
 *
 * Must be called once per fp_session_t before any other call; cfg must stay valid
 * for the lifetime of the session (it is referenced, not copied). send/send_ctx is
 * the injected transport (fp_task.c: ws_send_adapter/&s_ctx; local_protocol.c:
 * local_send_adapter/local_session_t*).
 * Called by: fountain_proto_start (fp_task.c), local_protocol_on_open
 * Related: fp_session_reset (per connection), fp_session_close (end of connection)
 */
void fp_session_init(fp_session_t *s, const fp_config_t *cfg,
                     fp_transport_send_t send, void *send_ctx) {
    memset(s, 0, sizeof(*s));
    s->cfg = cfg;
    s->send = send;
    s->send_ctx = send_ctx;
}

/* fp_session_reset — return the per-connection state to "not negotiated".
 *
 * Clears nonces/kid (by terminating the strings), the s2c replay window, both
 * sequence counters and the negotiated/running flags. Done on every WS connect
 * (before hello) and on disconnect; the cfg/transport binding stays. Unlike
 * fp_session_close it does not wipe the whole buffers (no zeroization).
 * Called by: on_ws (fp_task.c, FP_WS_CONNECTED / FP_WS_DISCONNECTED),
 *            local_protocol_on_open
 * Related: fp_session_close, fp_replay_reset
 */
void fp_session_reset(fp_session_t *s) {
    s->server_nonce[0] = s->client_nonce[0] = s->kid[0] = '\0';
    fp_replay_reset(&s->replay_s2c);
    s->c2s_seq = 0;
    s->report_seq = 0;
    s->negotiated = false;
    s->running = false;
}

/* fp_session_close — end of connection: zeroize all session-scoped secrets.
 *
 * Same state transition as fp_session_reset, but the nonce/kid buffers are wiped
 * completely so nothing leaks into a later connection reusing the same slot
 * (relevant for the local server, whose local_session_t slots are recycled).
 * Called by: local_server.c session cleanup (slot release)
 * Related: fp_session_reset
 */
void fp_session_close(fp_session_t *s) {
    /* End of a connection (local server sessions come and go): wipe the
     * session-scoped auth material completely — nonces/kid must not leak
     * into a later connection on the same slot (firmware_server.md §28). */
    memset(s->server_nonce, 0, sizeof s->server_nonce);
    memset(s->client_nonce, 0, sizeof s->client_nonce);
    memset(s->kid, 0, sizeof s->kid);
    fp_session_reset(s);
}

/* ----- hello / ota_check ------------------------------------------------ */

/* fp_session_hello_send — open the protocol handshake on a fresh connection.
 *
 * Generates a new 16-byte client nonce (base64 -> s->client_nonce; it is part of
 * every MAC of this session), then sends the unsigned hello carrying device_id,
 * protocol version (FP_WIRE_VERSION), fw/hw versions, boot_reason, the offered auth
 * schemes/kids and the client nonce. msg_id is the literal "hello-1" (unique per
 * connection, which is the correlation scope). The server answers with hello_ack
 * (handle_hello_ack). Note: boot_reason is the constant "power_on" — the real
 * esp_reset_reason() lives in DP System_Reset_Reason and is not wired in here.
 * Called by: on_ws (fp_task.c, FP_WS_CONNECTED), local_protocol_on_open
 * Calls: rand16, fp_auth_base64_encode, fp_hello_build, fp_envelope_build, send_msg
 * Related: handle_hello_ack (next step), fp_session_reset (must precede this)
 */
bool fp_session_hello_send(fp_session_t *s) {
    uint8_t nb[16];
    rand16(nb);
    char *b64 = fp_auth_base64_encode(nb, sizeof nb);
    if (!b64) return false;
    snprintf(s->client_nonce, sizeof s->client_nonce, "%s", b64);
    free(b64);

    fp_hello_t h = {0};
    h.device_id = s->cfg->device_id;          h.has_device_id = true;
    h.protocol_version = FP_WIRE_VERSION;      h.has_protocol_version = true;
    h.fw_version = s->cfg->fw_version;          h.has_fw_version = true;
    if (s->cfg->hw_rev) { h.hw_rev = s->cfg->hw_rev; h.has_hw_rev = true; }
    h.boot_reason = "power_on";                h.has_boot_reason = true;

    cJSON *sch = cJSON_CreateArray();
    array_add_str(sch, FP_AUTH_SCHEME);
    h.auth_schemes = sch; h.has_auth_schemes = true;
    cJSON *kids = cJSON_CreateArray();
    array_add_str(kids, s->cfg->auth_kid);
    h.auth_kids = kids; h.has_auth_kids = true;
    h.client_nonce = s->client_nonce; h.has_client_nonce = true;

    cJSON *body = fp_hello_build(&h);   /* duplicates sch/kids */
    cJSON_Delete(sch);
    cJSON_Delete(kids);

    cJSON *msg = fp_envelope_build(FP_MSG_HELLO, body, s->cfg->serial,
                                   "hello-1", NULL, fp_now_ms());
    FP_LOGI(TAG, "→ hello");
    return send_msg(s, msg);
}

/* ota_check_send — send the signed ota_check (session proof) after hello_ack.
 *
 * Body: current_version (+ hw_rev). This is the FIRST signed c2s frame: by signing
 * it with the fresh server_nonce/kid the device proves possession of the HMAC key.
 * The server replies with ota_none (-> running) or ota_available (-> on_ota).
 * Returns false if signing fails (message is freed) or the transport refuses.
 * Called by: handle_hello_ack
 * Calls: fp_ota_check_build, fp_envelope_build, sign_c2s, send_msg
 * Related: fp_session_message_handle (FP_MSG_OTA_NONE / FP_MSG_OTA_AVAILABLE)
 */
static bool ota_check_send(fp_session_t *s) {
    fp_ota_check_t o = {0};
    o.current_version = s->cfg->fw_version; o.has_current_version = true;
    if (s->cfg->hw_rev) { o.hw_rev = s->cfg->hw_rev; o.has_hw_rev = true; }
    cJSON *body = fp_ota_check_build(&o);
    cJSON *msg = fp_envelope_build(FP_MSG_OTA_CHECK, body, s->cfg->serial,
                                   "chk-1", NULL, fp_now_ms());
    if (!sign_c2s(s, msg)) { cJSON_Delete(msg); return false; }
    FP_LOGI(TAG, "→ ota_check [signed seq=%ld] (Session-Proof)", s->c2s_seq);
    return send_msg(s, msg);
}

/* ----- periodic senders ----------------------------------------------- */

/* fp_session_heartbeat_send — send the unsigned periodic heartbeat.
 *
 * Only while running (after ota_none); returns false otherwise. Body: uptime_s,
 * fw_version, fault_active. fault_active comes from the optional cfg->fault_active
 * probe (Fountainer: latched pump fault); without a probe it is false. Until
 * 2026-11-04 it was hard-coded false although the server shows it in the UI.
 * Called by: task_fn (fp_task.c) on the heartbeat_s grid (60 s in slow mode)
 * Calls: fp_heartbeat_build, fp_envelope_build, send_msg
 * Related: fountain_proto_slow_mode_set, server offline watchdog (>= 150 s)
 */
bool fp_session_heartbeat_send(fp_session_t *s, uint32_t uptime_s) {
    if (!s->running) return false;
    fp_heartbeat_t h = {0};
    h.uptime_s = uptime_s; h.has_uptime_s = true;
    h.fw_version = s->cfg->fw_version; h.has_fw_version = true;
    h.fault_active = s->cfg->fault_active ? s->cfg->fault_active(s->cfg->user) : false;
    h.has_fault_active = true;
    cJSON *body = fp_heartbeat_build(&h);
    cJSON *msg = fp_envelope_build(FP_MSG_HEARTBEAT, body, s->cfg->serial,
                                   NULL, NULL, fp_now_ms());
    return send_msg(s, msg);
}

/* dp_report_send_obj — wrap a filled dp object into a dp_report and send it.
 *
 * Takes over `dp` (deleted after fp_dp_report_build duplicated it). Stamps
 * s->report_seq++ so full, named and on-change reports share ONE monotonic
 * sequence per connection.
 * Called by: dp_report_send_names, fp_session_dp_changes_send
 * Calls: fp_dp_report_build, fp_envelope_build, send_msg
 */
static bool dp_report_send_obj(fp_session_t *s, cJSON *dp, const char *in_reply_to) {
    fp_dp_report_t r = {0};
    r.seq = s->report_seq++; r.has_seq = true;
    r.dp = dp; r.has_dp = true;
    cJSON *body = fp_dp_report_build(&r);    /* duplicates dp */
    cJSON_Delete(dp);
    cJSON *msg = fp_envelope_build(FP_MSG_DP_REPORT, body, s->cfg->serial,
                                   NULL, in_reply_to, fp_now_ms());
    return send_msg(s, msg);
}

/* dp_report_send_names — build and send one dp_report body.
 *
 * names == NULL -> full snapshot; otherwise only the requested datapoints. The
 * application fills the dp object through cfg->fill_snapshot (task_com.c
 * cb_fill_snapshot -> dp_report_full / dp_read_into; the local server uses the
 * no-reset variant). Each report carries s->report_seq++ (per connection).
 * in_reply_to is the msg_id of the triggering dp_read, or NULL for periodic reports.
 * Called by: fp_session_dp_report_send, handle_dp_read
 * Calls: fp_config_t.fill_snapshot, dp_report_send_obj
 * Related: fp_session_dp_changes_send (on-change variant, same seq counter)
 */
static bool dp_report_send_names(fp_session_t *s, const char *in_reply_to,
                                 const cJSON *names) {
    cJSON *dp = cJSON_CreateObject();
    if (s->cfg->fill_snapshot) s->cfg->fill_snapshot(dp, names, s->cfg->user);
    return dp_report_send_obj(s, dp, in_reply_to);
}

/* fp_session_dp_report_send — send a FULL periodic dp_report.
 *
 * Thin wrapper over dp_report_send_names(names = NULL). Not gated on `running`
 * (the caller is); the full report also resets the on-change baseline in the
 * datapoint store (dp_report_full).
 * Called by: task_fn (fp_task.c) on the report_s grid (10 s, 60 s in slow mode)
 * Related: fp_session_dp_changes_send, DP store dp_report_full (datapoints.c)
 */
bool fp_session_dp_report_send(fp_session_t *s, const char *in_reply_to) {
    return dp_report_send_names(s, in_reply_to, NULL);
}

/* fp_session_dp_changes_send — send a dp_report with only the changed points.
 *
 * On-change report: sends a dp_report carrying ONLY the changed points
 * (from cfg->fill_changes). Returns true also when nothing changed (or when the
 * callback is not configured, as in the local server's fp_config_t). Shares
 * report_seq with the full reports, so the server sees one monotonic sequence.
 * Called by: task_fn (fp_task.c) once per second between full reports
 * Calls: fp_config_t.fill_changes (task_com.c cb_fill_changes -> dp_report_changes),
 *        dp_report_send_obj
 * Related: dp_list.def deadband column (analog change threshold)
 */
bool fp_session_dp_changes_send(fp_session_t *s) {
    if (!s->cfg->fill_changes) return true;
    cJSON *dp = cJSON_CreateObject();
    int n = s->cfg->fill_changes(dp, s->cfg->user);
    if (n <= 0) { cJSON_Delete(dp); return true; }
    return dp_report_send_obj(s, dp, NULL);
}

/* ----- incoming messages ------------------------------------------- */

/* handle_hello_ack — complete negotiation and fire the session proof.
 *
 * accepted=false (reason logged) or a missing server_nonce/auth_kid leaves the
 * session un-negotiated (the server will close; fp_task restarts via reconnect).
 * Otherwise stores server_nonce + kid, sets negotiated=true and immediately sends the
 * signed ota_check. `running` stays false until ota_none / ota_failed_note.
 * Called by: fp_session_message_handle (FP_MSG_HELLO_ACK)
 * Calls: str_of, ota_check_send
 * Related: fp_session_negotiated(), fp_session_hello_send (previous step)
 */
static void handle_hello_ack(fp_session_t *s, const cJSON *m) {
    const cJSON *acc = cJSON_GetObjectItemCaseSensitive(m, "accepted");
    if (!cJSON_IsTrue(acc)) {
        const char *why = str_of(m, "reason");
        FP_LOGW(TAG, "hello_ack accepted=false (%s)", why ? why : "-");
        return;
    }
    const char *sn = str_of(m, "server_nonce");
    const char *kid = str_of(m, "auth_kid");
    if (!sn || !kid) { FP_LOGE(TAG, "hello_ack without server_nonce/auth_kid"); return; }
    snprintf(s->server_nonce, sizeof s->server_nonce, "%s", sn);
    snprintf(s->kid, sizeof s->kid, "%s", kid);
    s->negotiated = true;
    const char *scope = str_of(m, "auth_scope");
    FP_LOGI(TAG, "← hello_ack accepted (scope=%s, kid=%s) → v2 ok",
            scope ? scope : "-", s->kid);
    ota_check_send(s);
}

/* handle_dp_read — answer an UNSIGNED s2c dp_read with a dp_report.
 *
 * dp_read needs no auth (read-only, auth=none in fountain_msgs meta) and is served
 * in any state after connect — also before ota_none. The reply carries
 * in_reply_to = msg_id of the request.
 * Called by: fp_session_message_handle (FP_MSG_DP_READ)
 * Calls: dp_report_send_names
 * Related: task_com.c cb_fill_snapshot (named read also wakes power_mgmt)
 */
static void handle_dp_read(fp_session_t *s, const cJSON *m) {
    /* names == [] means full snapshot (spec §7.x); otherwise only the named ones. */
    const cJSON *names = cJSON_GetObjectItemCaseSensitive(m, "names");
    if (names && (!cJSON_IsArray(names) || cJSON_GetArraySize(names) == 0))
        names = NULL;
    dp_report_send_names(s, str_of(m, "msg_id"), names);
}

/* handle_log_read — serve log_read / log_read_prev with a log_batch reply.
 *
 * log_read / log_read_prev (auth=control): the app callback fills the
 * log_batch body from the logging component's ring/flash tier. Unverified requests
 * are silently dropped (no reply). Request fields: since_seq (cursor), min_level
 * (0 = all), max_records (FP_LOG_BATCH_DEFAULT_RECORDS, clamped to
 * FP_LOG_BATCH_MAX_RECORDS for the WS frame bound; the app further caps by byte
 * budget). Without fill_log_batch an empty batch with
 * boot_id 0 is returned. Reply in_reply_to = request msg_id.
 * Called by: fp_session_message_handle (FP_MSG_LOG_READ / FP_MSG_LOG_READ_PREV,
 *            only while running)
 * Calls: verify_s2c, fp_config_t.fill_log_batch (task_com_fill_log_batch),
 *        fp_envelope_build, send_msg
 * Related: handle_log_ack_prev (server acknowledges the previous-boot slot)
 */
static void handle_log_read(fp_session_t *s, const cJSON *m, bool prev_boot) {
    if (!verify_s2c(s, m)) return;

    uint32_t since       = (uint32_t)num_of(m, "since_seq", 0);
    uint8_t  min_level   = (uint8_t)num_of(m, "min_level", 0);   /* 0 = no filter */
    uint16_t max_records = (uint16_t)num_of(m, "max_records", FP_LOG_BATCH_DEFAULT_RECORDS);
    if (max_records > FP_LOG_BATCH_MAX_RECORDS)
        max_records = FP_LOG_BATCH_MAX_RECORDS;     /* WS frame bound */

    cJSON *body = cJSON_CreateObject();
    if (s->cfg->fill_log_batch) {
        s->cfg->fill_log_batch(body, since, min_level, max_records,
                               prev_boot, s->cfg->user);
    } else {
        cJSON_AddNumberToObject(body, "boot_id", 0);
        cJSON_AddArrayToObject(body, "records");
    }
    cJSON *msg = fp_envelope_build(FP_MSG_LOG_BATCH, body, s->cfg->serial,
                                   NULL, str_of(m, "msg_id"), fp_now_ms());
    send_msg(s, msg);
}

/* handle_history_read — serve history_read with a history_batch reply.
 *
 * history_read (auth=control): Druck-Historie nachlesen — Muster log_read.
 * Same shape as handle_log_read for the 1-Hz pressure history: since_seq cursor,
 * max_samples (FP_HISTORY_DEFAULT_SAMPLES, clamped to FP_HISTORY_MAX_SAMPLES so
 * the reply fits the local server's 4-KB frame). Unverified requests are dropped without reply; without
 * fill_history_batch an empty sample list with next_seq 1 is returned.
 * Called by: fp_session_message_handle (FP_MSG_HISTORY_READ, only while running)
 * Calls: verify_s2c, fp_config_t.fill_history_batch (task_com_fill_history_batch),
 *        fp_envelope_build, send_msg
 * Related: pressure_history component, DP Pressure_Hist_* diagnostics
 */
static void handle_history_read(fp_session_t *s, const cJSON *m) {
    if (!verify_s2c(s, m)) return;

    uint32_t since       = (uint32_t)num_of(m, "since_seq", 0);
    uint32_t max_samples = (uint32_t)num_of(m, "max_samples", FP_HISTORY_DEFAULT_SAMPLES);
    if (max_samples > FP_HISTORY_MAX_SAMPLES)
        max_samples = FP_HISTORY_MAX_SAMPLES;       /* lokales 4-KB-Frame-Limit */

    cJSON *body = cJSON_CreateObject();
    if (s->cfg->fill_history_batch) {
        s->cfg->fill_history_batch(body, since, max_samples, s->cfg->user);
    } else {
        cJSON_AddArrayToObject(body, "samples");
        cJSON_AddNumberToObject(body, "next_seq", 1);
    }
    cJSON *msg = fp_envelope_build(FP_MSG_HISTORY_BATCH, body, s->cfg->serial,
                                   NULL, str_of(m, "msg_id"), fp_now_ms());
    send_msg(s, msg);
}

/* handle_log_ack_prev — server acknowledged the previous-boot log slot.
 *
 * Verified control message; forwards boot_id to cfg->on_log_ack_prev (task_com ->
 * logging_ack_previous_boot, which releases the flash slot) and replies with
 * log_ack_result {ok}. Without the callback ok=false. Unverified -> no reply.
 * Called by: fp_session_message_handle (FP_MSG_LOG_ACK_PREV, only while running)
 * Calls: verify_s2c, fp_config_t.on_log_ack_prev, fp_envelope_build, send_msg
 * Related: handle_log_read(prev_boot = true)
 */
static void handle_log_ack_prev(fp_session_t *s, const cJSON *m) {
    if (!verify_s2c(s, m)) return;
    uint32_t boot_id = (uint32_t)num_of(m, "boot_id", 0);

    bool ok = s->cfg->on_log_ack_prev
                  ? s->cfg->on_log_ack_prev(boot_id, s->cfg->user) : false;
    cJSON *body = cJSON_CreateObject();
    cJSON_AddBoolToObject(body, "ok", ok);
    cJSON *msg = fp_envelope_build(FP_MSG_LOG_ACK_RESULT, body, s->cfg->serial,
                                   NULL, str_of(m, "msg_id"), fp_now_ms());
    send_msg(s, msg);
}

/* handle_command — execute a verified s2c command and ALWAYS answer.
 *
 * Unlike the log/history handlers a command gets a command_result even when auth
 * fails (status=rejected, error=auth_failed) so the server can correlate it. On a
 * valid MAC the application decides via cfg->on_command (task_com.c cb_on_command ->
 * task_com_apply_command -> command module / link_fault; NULL in the local server's
 * read-only phase -> rejected/unknown_command). The result echoes "command" unless
 * the callback already set it. Runs synchronously in the caller's context (WS client
 * task) — the callbacks must not block (OTA start goes to its own task).
 * Called by: fp_session_message_handle (FP_MSG_COMMAND, only while running)
 * Calls: verify_s2c, fp_config_t.on_command, fp_envelope_build, send_msg
 * Related: handle_dp_write (same pattern for configuration writes)
 */
static void handle_command(fp_session_t *s, const cJSON *m) {
    const char *mid = str_of(m, "msg_id");
    const char *cmd = str_of(m, "command");
    cJSON *result = cJSON_CreateObject();
    if (verify_s2c(s, m)) {
        if (s->cfg->on_command) {
            s->cfg->on_command(m, result, s->cfg->user);
        } else {
            cJSON_AddStringToObject(result, "status", "rejected");
            cJSON_AddStringToObject(result, "error", "unknown_command");
        }
    } else {
        cJSON_AddStringToObject(result, "status", "rejected");
        cJSON_AddStringToObject(result, "error", "auth_failed");
    }
    if (!cJSON_GetObjectItem(result, "command"))
        cJSON_AddStringToObject(result, "command", cmd ? cmd : "");
    cJSON *msg = fp_envelope_build(FP_MSG_COMMAND_RESULT, result,
                                   s->cfg->serial, NULL, mid, fp_now_ms());
    send_msg(s, msg);
}

/* handle_dp_write — apply a verified s2c dp_write batch and answer.
 *
 * Always replies with dp_write_result (in_reply_to = msg_id). Auth failure ->
 * status=rejected with errors{"_":"auth_failed"}; otherwise the "dp" object goes to
 * cfg->on_dp_write (task_com.c cb_on_dp_write -> task_com_apply_dp_write ->
 * dp_write_batch, with Network_Save / Log_Command interception), which fills
 * status/errors/readback. Without callback -> rejected.
 * Called by: fp_session_message_handle (FP_MSG_DP_WRITE, only while running)
 * Calls: verify_s2c, fp_config_t.on_dp_write, fp_envelope_build, send_msg
 * Related: datapoints.c dp_write_batch (atomic all-or-nothing), EVT_DP_WRITTEN
 */
static void handle_dp_write(fp_session_t *s, const cJSON *m) {
    const char *mid = str_of(m, "msg_id");
    cJSON *result = cJSON_CreateObject();
    if (verify_s2c(s, m)) {
        const cJSON *dp = cJSON_GetObjectItemCaseSensitive(m, "dp");
        if (s->cfg->on_dp_write) {
            s->cfg->on_dp_write(dp, result, s->cfg->user);
        } else {
            cJSON_AddStringToObject(result, "status", "rejected");
        }
    } else {
        cJSON_AddStringToObject(result, "status", "rejected");
        cJSON *errs = cJSON_AddObjectToObject(result, "errors");
        cJSON_AddStringToObject(errs, "_", "auth_failed");
    }
    cJSON *msg = fp_envelope_build(FP_MSG_DP_WRITE_RESULT, result,
                                   s->cfg->serial, NULL, mid, fp_now_ms());
    send_msg(s, msg);
}

/* fp_session_message_handle — parse one received text frame and dispatch it.
 *
 * Entry point for every inbound frame. Returns false only for invalid JSON;
 * unknown/unhandled types are logged and return true. Dispatch rules:
 *   - hello_ack, dp_read: served in any state after connect
 *   - ota_none: running=true, fires cfg->on_ready (task_com -> EVT_SESSION_READY)
 *   - command, dp_write, log_read*, log_ack_prev, history_read: ONLY while running,
 *     otherwise silently ignored (no half-established write access)
 *   - ota_available: MAC verified, then cfg->on_ota (task_com -> ota_start) — the
 *     callback runs inside this call, i.e. inside the owner's lock (see fp_task.c)
 *   - ota_cancel: verified and logged; cancellation itself is not implemented
 * Context: WS client task (via on_ws in fp_task.c, under s_ctx.lock) or the local
 * server's httpd worker (local_protocol_on_frame).
 * Calls: cJSON_Parse, fp_envelope_type, handle_* functions, verify_s2c,
 *        fp_config_t.on_ready / on_ota
 * Related: fp_session_t.running / negotiated, fp_session_ota_failed_note
 */
bool fp_session_message_handle(fp_session_t *s, const char *json) {
    cJSON *m = cJSON_Parse(json);
    if (!m) { FP_LOGW(TAG, "invalid JSON received"); return false; }
    fp_msg_type_t t = fp_envelope_type(m);

    switch (t) {
        case FP_MSG_HELLO_ACK: handle_hello_ack(s, m); break;
        case FP_MSG_OTA_NONE:
            s->running = true;
            FP_LOGI(TAG, "<- ota_none -> operation starts");
            if (s->cfg->on_ready) s->cfg->on_ready(s->cfg->user);
            break;
        case FP_MSG_DP_READ:  handle_dp_read(s, m);  break;
        /* Control-Nachrichten (Schreiben/Kommandos/Log-Pull) erst im RUNNING-
         * Zustand (nach ota_none) — nicht schon nach hello_ack. Sonst werden
         * sie ignoriert (kein halb-etablierter Schreibzugriff). */
        case FP_MSG_COMMAND:  if (s->running) handle_command(s, m);  break;
        case FP_MSG_DP_WRITE: if (s->running) handle_dp_write(s, m); break;
        case FP_MSG_LOG_READ:      if (s->running) handle_log_read(s, m, false); break;
        case FP_MSG_LOG_READ_PREV: if (s->running) handle_log_read(s, m, true);  break;
        case FP_MSG_LOG_ACK_PREV:  if (s->running) handle_log_ack_prev(s, m);    break;
        case FP_MSG_HISTORY_READ:  if (s->running) handle_history_read(s, m);    break;
        case FP_MSG_OTA_AVAILABLE:
            /* MAC must be verified (scope=control); only then is the delivered
             * sha256/size/url server-attested (§H). Only afterwards start the OTA. */
            if (verify_s2c(s, m)) {
                FP_LOGI(TAG, "← ota_available (verifiziert) → on_ota");
                if (s->cfg->on_ota) s->cfg->on_ota(m, s->cfg->user);
            }
            break;
        case FP_MSG_OTA_CANCEL:
            if (verify_s2c(s, m))
                FP_LOGI(TAG, "<- ota_cancel (verified; cancellation not implemented)");
            break;
        default:
            FP_LOGI(TAG, "← %s (unbehandelt)", fp_msg_type_name(t));
            break;
    }
    cJSON_Delete(m);
    return true;
}
