// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/task_com.c — the application side of the Fountain
 * protocol shared by the cloud session, the local maintenance session and the
 * CANopen SDO path:
 *   - task_com_apply_command: link_fault, script transfer, command module,
 *     error codes, numeric argument handling
 *   - task_com_apply_dp_write against the REAL datapoint store: atomic batch,
 *     readback, EVT_DP_WRITTEN, the command points Network_Save / Log_Command /
 *     Script_Command (order, rejection, out-of-range values)
 *   - task_com_fill_log_batch / _history_batch: wire format, clamps, byte
 *     budget (smaller on a POOR link), previous-boot variant
 *   - task_com_start: configuration, WLAN-gated one-time start of the protocol
 *     component, and the cloud callbacks registered in fp_config_t
 * Device, logging, scripting and protocol component are test doubles.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tcheck.h"
#include "cJSON.h"
#include "command.h"
#include "datapoints.h"
#include "factory_config.h"
#include "fountain_proto.h"
#include "link_quality.h"
#include "logging.h"
#include "mock_net.h"
#include "network_config.h"
#include "ota_task.h"
#include "power_mgmt.h"
#include "pressure_history.h"
#include "pump_task.h"
#include "script_proto.h"
#include "scripting.h"
#include "stubs_common.h"
#include "task_com.h"
#include "wlan_com.h"

/* ---- test doubles ------------------------------------------------------------ */

/* Embedded PEMs (certs_gen.c on the target); writable here to test "absent". */
char g_tls_ca_pem[32]          = "EMB-CA";
char g_tls_client_cert_pem[32] = "EMB-CERT";
char g_tls_client_key_pem[32]  = "EMB-KEY";

static factory_config_t s_stFc = {
    .from_factory = false,
    .serial       = 0x0000000000C0FFEEULL,
    .device_id    = "esp32-0000000c0ffe",
    .hw_rev       = "rev-1.1",
    .server_host  = "factory.host",
    .server_port  = 4443,
    .bearer       = "bearer-xyz",
    .hmac_kid     = "1",
};
const factory_config_t *factory_config_get(void) { return &s_stFc; }

static struct {
    int  power_notes;
    /* link_quality */
    int  poor_set_calls; uint32_t poor_set_s; bool poor;
    /* script_proto / scripting */
    int  script_proto_calls; int script_cmd_calls; uint8_t script_cmd; bool script_cmd_ret;
    const char *script_err; uint16_t script_cmd_interval_seen;
    /* command module */
    int  map_calls; bool map_ret; char map_cmd[32]; char map_tgt[16]; bool map_tgt_null; uint32_t map_steps;
    int  exec_calls; bool exec_ret; bool exec_ok;
    /* network_config */
    int  save_calls; uint8_t save_action; uint16_t save_interval_seen;
    /* logging */
    int  clear_calls, flush_calls, ack_calls; uint32_t flush_ms, ack_boot; bool ack_ret;
    size_t log_n; size_t log_max_seen; uint32_t log_since_seen; uint8_t log_lvl_seen;
    log_stats_t log_stats; bool prev_avail; uint32_t prev_boot;
    int  read_since_calls, read_prev_calls;
    log_record_t log_tmpl;
    /* pressure history */
    size_t hist_n; size_t hist_max_seen; uint32_t hist_since_seen;
    /* ota / wlan / protocol / pump */
    int  ota_calls;
    wlan_state_cb_t wlan_cb; bool wlan_up;
    int  start_calls; bool start_ret; const fp_config_t *cfg;
    pm_state_t pump_state;
    int  alive_calls;
} t;

void power_mgmt_activity_note(void) { t.power_notes++; }
void link_quality_test_poor_set(uint32_t s) { t.poor_set_calls++; t.poor_set_s = s; }
bool link_quality_poor_get(void) { return t.poor; }

bool script_proto_command(const char *cmd, const cJSON *msg, cJSON *result_out)
{
    (void)msg;
    t.script_proto_calls++;
    if (!cmd || (strcmp(cmd, "script_put") && strcmp(cmd, "script_get"))) return false;
    cJSON_AddStringToObject(result_out, "status", "applied");
    cJSON_AddNumberToObject(result_out, "received", 1);
    return true;
}
bool scripting_command(uint8_t cmd, const char **err)
{
    t.script_cmd_calls++; t.script_cmd = cmd;
    t.script_cmd_interval_seen = DP_REF(Fon_Report_Interval);
    if (!t.script_cmd_ret && err) *err = t.script_err;
    return t.script_cmd_ret;
}
bool command_protocol_map(const char *cmd, const char *tgt, uint32_t steps, command_t *out)
{
    t.map_calls++;
    snprintf(t.map_cmd, sizeof t.map_cmd, "%s", cmd);
    t.map_tgt_null = (tgt == NULL);
    snprintf(t.map_tgt, sizeof t.map_tgt, "%s", tgt ? tgt : "");
    t.map_steps = steps;
    out->eId = CMD_RELAY_ON; out->ulArg = steps;
    return t.map_ret;
}
bool command_execute(const command_t *cmd, command_result_t *out)
{
    (void)cmd;
    t.exec_calls++;
    out->bOk = t.exec_ok; out->bRelayOn = false; out->bIsAuto = false;
    return t.exec_ret;
}
bool network_config_save_handle(uint8_t action)
{
    t.save_calls++; t.save_action = action;
    t.save_interval_seen = DP_REF(Fon_Report_Interval);
    return action >= 1 && action <= 4;
}

void logging_clear_runtime(void) { t.clear_calls++; }
void logging_flush(uint32_t ms) { t.flush_calls++; t.flush_ms = ms; }
bool logging_ack_previous_boot(uint32_t boot) { t.ack_calls++; t.ack_boot = boot; return t.ack_ret; }
void logging_stats_get(log_stats_t *st) { *st = t.log_stats; }
bool logging_previous_boot_available(uint32_t *boot) { *boot = t.prev_boot; return t.prev_avail; }
static size_t fill_records(uint32_t since, log_record_t *out, size_t max)
{
    size_t n = t.log_n < max ? t.log_n : max;
    for (size_t i = 0; i < n; i++) {
        out[i] = t.log_tmpl;
        out[i].ulSeq = since + 1 + (uint32_t)i;
    }
    return n;
}
size_t logging_read_since(uint32_t since, log_level_t lvl, log_record_t *out, size_t max,
                          log_stats_t *st)
{
    t.read_since_calls++;
    t.log_since_seen = since; t.log_lvl_seen = (uint8_t)lvl; t.log_max_seen = max;
    *st = t.log_stats;
    return fill_records(since, out, max);
}
size_t logging_read_previous_boot(uint32_t since, log_level_t lvl, log_record_t *out, size_t max)
{
    t.read_prev_calls++;
    t.log_since_seen = since; t.log_lvl_seen = (uint8_t)lvl; t.log_max_seen = max;
    return fill_records(since, out, max);
}

static const pressure_history_stats_t s_stHistStats = {
    .next_seq = 501, .first_seq_available = 401, .overwritten = 400, .high_watermark = 100, .count = 100,
};
size_t pressure_history_read_since(uint32_t since, pressure_sample_t *out, size_t max,
                                   pressure_history_stats_t *st)
{
    t.hist_since_seen = since; t.hist_max_seen = max;
    if (st) *st = s_stHistStats;
    size_t n = t.hist_n < max ? t.hist_n : max;
    for (size_t i = 0; i < n; i++) {
        out[i].sequence = since + 1 + (uint32_t)i;
        out[i].timestamp_ms = 1000u * (uint32_t)(i + 1);
        out[i].pressure_mbar = (uint16_t)(2500 + i);
        out[i].status = 1;
    }
    return n;
}
void pressure_history_stats_get(pressure_history_stats_t *st) { *st = s_stHistStats; }

void ota_start(const cJSON *msg) { (void)msg; t.ota_calls++; }
void wlan_com_state_cb_set(wlan_state_cb_t cb, void *ctx) { (void)ctx; t.wlan_cb = cb; }
bool wlan_com_connected_get(void) { return t.wlan_up; }
bool fountain_proto_start(const fp_config_t *cfg) { t.start_calls++; t.cfg = cfg; return t.start_ret; }
pm_state_t pump_state_get(void) { return t.pump_state; }
static void alive_hook(void) { t.alive_calls++; }

/* ---- helpers ------------------------------------------------------------------- */

static void reset(void)
{
    memset(&t, 0, sizeof t);
    t.map_ret = true; t.exec_ret = true; t.exec_ok = true; t.script_cmd_ret = true;
    t.start_ret = true;
    stub_reset();
}
static const char *res_str(const cJSON *res, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(res, key);
    return cJSON_IsString(it) ? it->valuestring : "";
}
/* Run task_com_apply_command on JSON text; caller deletes the result. */
static cJSON *cmd(const char *json)
{
    cJSON *msg = cJSON_Parse(json);
    cJSON *res = cJSON_CreateObject();
    task_com_apply_command(msg, res);
    cJSON_Delete(msg);
    return res;
}
/* Run task_com_apply_dp_write on the JSON text of the "dp" member. */
static cJSON *wr(const char *json)
{
    cJSON *dp = json ? cJSON_Parse(json) : NULL;
    cJSON *res = cJSON_CreateObject();
    task_com_apply_dp_write(dp, res);
    cJSON_Delete(dp);
    return res;
}
static const char *err_of(const cJSON *res, const char *key)
{
    return res_str(cJSON_GetObjectItemCaseSensitive(res, "errors"), key);
}

/* ---- tests ----------------------------------------------------------------------- */

static void test_tls_getters(void)
{
    TCHECK(!strcmp(task_com_tls_ca_get(), "EMB-CA"), "CA: embedded PEM");
    TCHECK(!strcmp(task_com_tls_client_cert_get(), "EMB-CERT") &&
           !strcmp(task_com_tls_client_key_get(), "EMB-KEY"), "client cert/key: embedded fallback");
    s_stFc.client_cert = "FACTORY-CERT"; s_stFc.client_key = "FACTORY-KEY";
    TCHECK(!strcmp(task_com_tls_client_cert_get(), "FACTORY-CERT") &&
           !strcmp(task_com_tls_client_key_get(), "FACTORY-KEY"), "client cert/key: factory partition first");
    s_stFc.client_cert = NULL; s_stFc.client_key = NULL;
    g_tls_ca_pem[0] = g_tls_client_cert_pem[0] = g_tls_client_key_pem[0] = '\0';
    TCHECK(task_com_tls_ca_get() == NULL && task_com_tls_client_cert_get() == NULL &&
           task_com_tls_client_key_get() == NULL, "no PEMs at all: NULL (plaintext fallback / local server off)");
    strcpy(g_tls_ca_pem, "EMB-CA"); strcpy(g_tls_client_cert_pem, "EMB-CERT");
    strcpy(g_tls_client_key_pem, "EMB-KEY");
}

static void test_apply_command(void)
{
    reset();
    cJSON *r = cmd("{\"command\":\"link_fault\",\"duration_steps\":30}");
    TCHECK(t.poor_set_calls == 1 && t.poor_set_s == 30 && !strcmp(res_str(r, "status"), "applied"),
           "link_fault: forces POOR for duration_steps seconds");
    TCHECK(t.map_calls == 0 && t.script_proto_calls == 0, "link_fault never reaches the device command module");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"link_fault\"}");
    TCHECK(t.poor_set_s == 60, "link_fault without duration: 60 s");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"link_fault\",\"duration_steps\":0}");
    TCHECK(t.poor_set_s == 60, "link_fault with duration 0: 60 s");
    cJSON_Delete(r);

    reset();
    r = cmd("{\"command\":\"script_put\",\"seq\":0,\"data\":\"x\"}");
    TCHECK(t.script_proto_calls == 1 && t.map_calls == 0 && !strcmp(res_str(r, "status"), "applied") &&
           cJSON_HasObjectItem(r, "received"), "script_put: handled by script_proto, result passed through");
    cJSON_Delete(r);

    reset();
    r = cmd("{\"command\":\"set_state\",\"target_state\":\"Auto\"}");
    TCHECK(t.map_calls == 1 && !strcmp(t.map_cmd, "set_state") && !strcmp(t.map_tgt, "Auto") &&
           t.map_steps == 0 && t.exec_calls == 1, "set_state: mapped and executed");
    TCHECK(!strcmp(res_str(r, "status"), "applied") && !cJSON_HasObjectItem(r, "error"), "set_state: applied");
    TCHECK(t.power_notes == 0, "shared apply logic does not note power activity");
    cJSON_Delete(r);

    r = cmd("{\"command\":\"turn_on_duration\",\"duration_steps\":4}");
    TCHECK(t.map_steps == 4 && t.map_tgt_null, "turn_on_duration: steps forwarded, no target");
    cJSON_Delete(r);

    /* Numeric edge cases of duration_steps. */
    r = cmd("{\"command\":\"turn_on_duration\",\"duration_steps\":\"4\"}");
    TCHECK(t.map_steps == 0, "duration_steps as a string: 0");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"turn_on_duration\",\"duration_steps\":-5}");
    TCHECK(t.map_steps == 0, "negative duration_steps: 0");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"turn_on_duration\",\"duration_steps\":1e12}");
    TCHECK(t.map_steps == UINT32_MAX, "duration_steps beyond 32 bit: saturates");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"turn_on_duration\",\"duration_steps\":2.9}");
    TCHECK(t.map_steps == 2, "fractional duration_steps: truncated");
    cJSON_Delete(r);

    /* Unknown / malformed. */
    reset();
    t.map_ret = false;
    r = cmd("{\"command\":\"self_destruct\"}");
    TCHECK(!strcmp(res_str(r, "status"), "rejected") && !strcmp(res_str(r, "error"), "unknown_command") &&
           t.exec_calls == 0, "unmappable command: rejected / unknown_command, nothing executed");
    cJSON_Delete(r);
    reset();
    r = cmd("{\"target_state\":\"On\"}");
    TCHECK(!strcmp(res_str(r, "error"), "unknown_command") && t.map_calls == 0 && t.exec_calls == 0,
           "message without command: unknown_command");
    cJSON_Delete(r);
    r = cmd("{\"command\":42}");
    TCHECK(!strcmp(res_str(r, "error"), "unknown_command") && t.map_calls == 0, "numeric command: unknown_command");
    cJSON_Delete(r);
    r = cmd("{\"command\":\"set_state\",\"target_state\":7}");
    TCHECK(t.map_calls == 1 && t.map_tgt_null, "numeric target_state: treated as absent");
    cJSON_Delete(r);

    /* Known command refused by the device logic. */
    reset();
    t.exec_ret = false;
    r = cmd("{\"command\":\"set_state\",\"target_state\":\"On\"}");
    TCHECK(!strcmp(res_str(r, "status"), "rejected") && !strcmp(res_str(r, "error"), "not_permitted"),
           "command refused by the device (execute false): not_permitted");
    cJSON_Delete(r);
    reset();
    t.exec_ok = false;
    r = cmd("{\"command\":\"set_state\",\"target_state\":\"On\"}");
    TCHECK(!strcmp(res_str(r, "error"), "not_permitted"), "command refused by the device (bOk false): not_permitted");
    cJSON_Delete(r);
}

static void test_apply_dp_write(void)
{
    reset();
    DP_REF(Fon_Report_Interval) = 10;

    /* malformed */
    cJSON *r = wr(NULL);
    TCHECK(!strcmp(res_str(r, "status"), "rejected") && !strcmp(err_of(r, "_"), "missing_dp"),
           "dp_write without dp: rejected / missing_dp");
    cJSON_Delete(r);
    r = wr("[1,2]");
    TCHECK(!strcmp(err_of(r, "_"), "missing_dp"), "dp as an array: missing_dp");
    cJSON_Delete(r);
    r = wr("\"Fon_Report_Interval\"");
    TCHECK(!strcmp(err_of(r, "_"), "missing_dp") && g_stub.publish_calls == 0, "dp as a string: missing_dp");
    cJSON_Delete(r);

    /* plain write */
    r = wr("{\"Fon_Report_Interval\":20}");
    TCHECK(!strcmp(res_str(r, "status"), "applied") && DP_REF(Fon_Report_Interval) == 20, "valid write applied");
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(
               cJSON_GetObjectItemCaseSensitive(r, "readback"), "Fon_Report_Interval")) == 20,
           "readback carries the written value");
    TCHECK(!cJSON_HasObjectItem(r, "errors") && !cJSON_HasObjectItem(r, "warning"), "no errors, no warning");
    TCHECK(g_stub.publish_count[EVT_DP_WRITTEN] == 1 && g_stub.publish_payload[0] == 1,
           "EVT_DP_WRITTEN with count 1");
    TCHECK(t.save_calls == 0 && t.power_notes == 0, "no Network_Save, no power note from the shared logic");
    cJSON_Delete(r);

    /* rejected batch: all-or-nothing */
    stub_reset();
    r = wr("{\"Fon_Report_Interval\":30,\"Fon_Max_Pressure\":\"high\"}");
    TCHECK(!strcmp(res_str(r, "status"), "rejected") && !strcmp(err_of(r, "Fon_Max_Pressure"), "type_mismatch"),
           "invalid value: rejected with the per-key error");
    TCHECK(DP_REF(Fon_Report_Interval) == 20, "rejected batch changes nothing (atomic)");
    TCHECK(g_stub.publish_count[EVT_DP_WRITTEN] == 0 && !cJSON_HasObjectItem(r, "readback"),
           "rejected batch: no event, no readback");
    cJSON_Delete(r);
    r = wr("{\"Fon_Report_Interval\":0}");
    TCHECK(!strcmp(err_of(r, "Fon_Report_Interval"), "out_of_range"), "below minimum: out_of_range");
    cJSON_Delete(r);
    r = wr("{\"No_Such_Point\":1}");
    TCHECK(!strcmp(err_of(r, "No_Such_Point"), "unknown_name"), "unknown point: unknown_name");
    cJSON_Delete(r);
    r = wr("{\"Net_Link_Score\":5}");
    TCHECK(!strcmp(err_of(r, "Net_Link_Score"), "read_only"), "read-only point: read_only");
    cJSON_Delete(r);

    /* Network_Save: executed AFTER the batch, only when the batch was applied. */
    reset();
    r = wr("{\"Fon_Report_Interval\":40,\"Network_Save\":1}");
    TCHECK(t.save_calls == 1 && t.save_action == 1 && t.save_interval_seen == 40,
           "Network_Save=1 runs after the other points were applied");
    TCHECK(!strcmp(res_str(r, "status"), "applied") &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(r, "network_save")) == 1,
           "result: applied + network_save 1");
    TCHECK(g_stub.publish_payload[0] == 2, "EVT_DP_WRITTEN counts the keys of the original message");
    cJSON_Delete(r);

    reset();
    r = wr("{\"Network_Save\":3}");
    TCHECK(t.save_calls == 1 && t.save_action == 3 && !strcmp(res_str(r, "status"), "applied"),
           "Network_Save alone (empty remaining batch) is executed");
    cJSON_Delete(r);

    reset();
    r = wr("{\"Fon_Report_Interval\":0,\"Network_Save\":2}");
    TCHECK(t.save_calls == 0 && !strcmp(res_str(r, "status"), "rejected"),
           "rejected batch: Network_Save (reboot!) is NOT executed");
    cJSON_Delete(r);

    reset();
    r = wr("{\"Network_Save\":9}");
    TCHECK(t.save_calls == 1 && !strcmp(res_str(r, "status"), "rejected") &&
           !strcmp(res_str(r, "error"), "invalid_network_save") && !cJSON_HasObjectItem(r, "network_save"),
           "unknown Network_Save action: rejected / invalid_network_save");
    TCHECK(g_stub.publish_count[EVT_DP_WRITTEN] == 0, "no EVT_DP_WRITTEN for a rejected save");
    cJSON_Delete(r);

    /* Values outside 0..255 must not alias a valid action (257 -> 1, 258 -> 2 = reboot). */
    static const char *const apstr[] = {
        "{\"Network_Save\":257}", "{\"Network_Save\":258}", "{\"Network_Save\":260}",
        "{\"Network_Save\":65537}", "{\"Network_Save\":4294967297}", "{\"Network_Save\":-255}",
        "{\"Network_Save\":-1}", "{\"Network_Save\":1e300}",
    };
    for (size_t i = 0; i < sizeof apstr / sizeof apstr[0]; i++) {
        reset();
        r = wr(apstr[i]);
        TCHECK(!(t.save_calls && t.save_action >= 1 && t.save_action <= 4) &&
               !strcmp(res_str(r, "error"), "invalid_network_save"),
               "%s executes no save action and is rejected", apstr[i]);
        cJSON_Delete(r);
    }
    reset();
    r = wr("{\"Network_Save\":\"2\",\"Fon_Report_Interval\":41}");
    TCHECK(t.save_calls == 0 && !strcmp(res_str(r, "status"), "applied") && DP_REF(Fon_Report_Interval) == 41,
           "Network_Save as a string: no action, rest of the batch applied");
    cJSON_Delete(r);
    reset();
    r = wr("{\"Network_Save\":0}");
    TCHECK(t.save_calls == 0 && !strcmp(res_str(r, "status"), "applied"), "Network_Save=0: no action");
    cJSON_Delete(r);

    /* Log_Command: executed immediately. */
    reset();
    r = wr("{\"Log_Command\":1}");
    TCHECK(t.clear_calls == 1 && !strcmp(res_str(r, "status"), "applied"), "Log_Command=1 clears the RAM ring");
    cJSON_Delete(r);
    r = wr("{\"Log_Command\":2}");
    TCHECK(t.ack_calls == 1 && t.ack_boot == 0, "Log_Command=2 acknowledges the previous-boot slot (any boot id)");
    cJSON_Delete(r);
    r = wr("{\"Log_Command\":3}");
    TCHECK(t.flush_calls == 1 && t.flush_ms == 200, "Log_Command=3 flushes (200 ms)");
    cJSON_Delete(r);
    r = wr("{\"Log_Command\":4}");
    cJSON_Delete(r);
    r = wr("{\"Log_Command\":257}");
    cJSON_Delete(r);
    r = wr("{\"Log_Command\":-1}");
    TCHECK(t.clear_calls == 1 && t.ack_calls == 1 && t.flush_calls == 1,
           "unknown / out-of-range Log_Command values do nothing (257 is not 1)");
    cJSON_Delete(r);
    reset();
    r = wr("{\"Log_Command\":1,\"Fon_Report_Interval\":0}");
    TCHECK(t.clear_calls == 1 && !strcmp(res_str(r, "status"), "rejected"),
           "Log_Command runs even when the remaining batch is rejected (documented order)");
    cJSON_Delete(r);

    /* Script_Command: after the batch; failure reason forwarded. */
    reset();
    r = wr("{\"Fon_Report_Interval\":42,\"Script_Command\":2}");
    TCHECK(t.script_cmd_calls == 1 && t.script_cmd == 2 && t.script_cmd_interval_seen == 42,
           "Script_Command runs after the other points were applied");
    TCHECK(!strcmp(res_str(r, "status"), "applied") &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(r, "script_command")) == 2,
           "result: applied + script_command 2");
    cJSON_Delete(r);
    reset();
    t.script_cmd_ret = false; t.script_err = "no_upload";
    r = wr("{\"Script_Command\":1}");
    TCHECK(!strcmp(res_str(r, "status"), "rejected") && !strcmp(res_str(r, "error"), "no_upload"),
           "failed Script_Command: rejected with the scripting error");
    cJSON_Delete(r);
    t.script_err = NULL;
    r = wr("{\"Script_Command\":1}");
    TCHECK(!strcmp(res_str(r, "error"), "script_failed"), "failed Script_Command without reason: script_failed");
    cJSON_Delete(r);
    reset();
    r = wr("{\"Script_Command\":1,\"Fon_Report_Interval\":0}");
    TCHECK(t.script_cmd_calls == 0, "rejected batch: Script_Command not executed");
    cJSON_Delete(r);
    reset();
    r = wr("{\"Script_Command\":257}");
    TCHECK(t.script_cmd_calls == 1 && t.script_cmd == 255, "Script_Command 257 does not alias command 1");
    cJSON_Delete(r);

    /* The caller's dp object is not modified (command points stripped from a copy). */
    cJSON *dp = cJSON_Parse("{\"Network_Save\":1,\"Log_Command\":3,\"Fon_Report_Interval\":43}");
    r = cJSON_CreateObject();
    task_com_apply_dp_write(dp, r);
    TCHECK(cJSON_GetArraySize(dp) == 3 && cJSON_HasObjectItem(dp, "Network_Save"),
           "the verified message is left untouched");
    cJSON_Delete(dp);
    cJSON_Delete(r);
}

static void test_log_batch(void)
{
    reset();
    t.log_stats = (log_stats_t){ .ulBootId = 0xB007, .ulFirstSeqAvailable = 5, .ulNextSeq = 300, .ulDropped = 4 };
    t.log_tmpl = (log_record_t){ .ulUptimeMs = 123456, .usEventId = 901, .ucModuleId = 7, .ucLevel = 2,
                                 .ucArgc = 2, .aslArgs = { -5, 77 }, .strText = "hello" };
    t.log_n = 3;
    cJSON *b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 10, 3, 50, false, NULL);
    TCHECK(t.read_since_calls == 1 && t.log_since_seen == 10 && t.log_lvl_seen == 3 && t.log_max_seen == 50,
           "log_read: cursor, level and limit forwarded to the ring");
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(b, "boot_id")) == 0xB007 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "first_seq_available")) == 5 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "next_seq")) == 300 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "dropped_count")) == 4, "log_batch: ring metadata");
    TCHECK(cJSON_IsFalse(cJSON_GetObjectItem(b, "overflow")), "cursor inside the ring: overflow false");
    const cJSON *recs = cJSON_GetObjectItem(b, "records");
    TCHECK(cJSON_GetArraySize(recs) == 3, "three records");
    const cJSON *r0 = cJSON_GetArrayItem(recs, 0);
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(r0, "s")) == 11 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(r0, "u")) == 123456 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(r0, "ev")) == 901 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(r0, "mod")) == 7 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(r0, "lvl")) == 2, "record: s/u/ev/mod/lvl");
    const cJSON *a = cJSON_GetObjectItem(r0, "a");
    TCHECK(cJSON_GetArraySize(a) == 2 && cJSON_GetNumberValue(cJSON_GetArrayItem(a, 0)) == -5 &&
           cJSON_GetNumberValue(cJSON_GetArrayItem(a, 1)) == 77, "record: signed args");
    TCHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(r0, "t")), "hello"), "record: text");
    cJSON_Delete(b);

    /* Compact form: no args array / no text member when empty. */
    t.log_tmpl.ucArgc = 0; t.log_tmpl.strText[0] = '\0'; t.log_n = 1;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 3, 0, 10, false, NULL);
    r0 = cJSON_GetArrayItem(cJSON_GetObjectItem(b, "records"), 0);
    TCHECK(!cJSON_HasObjectItem(r0, "a") && !cJSON_HasObjectItem(r0, "t"), "record without args/text stays compact");
    TCHECK(cJSON_IsTrue(cJSON_GetObjectItem(b, "overflow")), "cursor 3 with first available 5: overflow");
    cJSON_Delete(b);
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 4, 0, 10, false, NULL);
    TCHECK(cJSON_IsFalse(cJSON_GetObjectItem(b, "overflow")), "cursor 4 with first available 5: contiguous, no overflow");
    cJSON_Delete(b);

    /* Record limit. */
    t.log_n = 1000;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 0, 0, 60000, false, NULL);
    TCHECK(t.log_max_seen == FP_LOG_BATCH_MAX_RECORDS &&
           cJSON_GetArraySize(cJSON_GetObjectItem(b, "records")) == FP_LOG_BATCH_MAX_RECORDS,
           "max_records clamped to %d", FP_LOG_BATCH_MAX_RECORDS);
    cJSON_Delete(b);
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 0, 0, 0, false, NULL);
    TCHECK(cJSON_GetArraySize(cJSON_GetObjectItem(b, "records")) == 0 && cJSON_HasObjectItem(b, "next_seq"),
           "max_records 0: metadata only");
    cJSON_Delete(b);

    /* Byte budget: longest records (47 chars text, 4 args). */
    memset(t.log_tmpl.strText, 'T', LOG_MAX_TEXT - 1);
    t.log_tmpl.strText[LOG_MAX_TEXT - 1] = '\0';
    t.log_tmpl.ucArgc = 4;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 0, 0, 128, false, NULL);
    int nGood = cJSON_GetArraySize(cJSON_GetObjectItem(b, "records"));
    char *txt = cJSON_PrintUnformatted(b);
    TCHECK(nGood == 128 && strlen(txt) < 24000, "good link: 128 worst-case records fit (%u bytes)", (unsigned)strlen(txt));
    free(txt);
    cJSON_Delete(b);
    t.poor = true;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 0, 0, 128, false, NULL);
    int nPoor = cJSON_GetArraySize(cJSON_GetObjectItem(b, "records"));
    txt = cJSON_PrintUnformatted(b);
    TCHECK(nPoor > 0 && nPoor < nGood && strlen(txt) <= 4000 + 200,
           "POOR link: batch cut to the small budget (%d records, %u bytes)", nPoor, (unsigned)strlen(txt));
    const cJSON *last = cJSON_GetArrayItem(cJSON_GetObjectItem(b, "records"), nPoor - 1);
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(last, "s")) == nPoor,
           "cut batch is a gap-free prefix (the server re-polls from the last seq)");
    free(txt);
    cJSON_Delete(b);
    t.poor = false;

    /* Previous boot. */
    reset();
    t.log_tmpl = (log_record_t){ .usEventId = 5, .ucLevel = 1 };
    t.log_n = 2; t.prev_avail = true; t.prev_boot = 0xABCD;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 7, 1, 20, true, NULL);
    TCHECK(t.read_prev_calls == 1 && t.read_since_calls == 0 && t.log_since_seen == 7,
           "log_read_prev reads the flash slot with the same cursor");
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(b, "boot_id")) == 0xABCD &&
           cJSON_IsTrue(cJSON_GetObjectItem(b, "available")) &&
           cJSON_GetArraySize(cJSON_GetObjectItem(b, "records")) == 2 &&
           !cJSON_HasObjectItem(b, "next_seq"), "log_read_prev: boot_id, available, records");
    cJSON_Delete(b);
    t.prev_avail = false;
    b = cJSON_CreateObject();
    task_com_fill_log_batch(b, 0, 1, 20, true, NULL);
    TCHECK(t.read_prev_calls == 1 && cJSON_IsFalse(cJSON_GetObjectItem(b, "available")) &&
           cJSON_GetArraySize(cJSON_GetObjectItem(b, "records")) == 0,
           "no previous-boot slot: available false, empty records, slot not read");
    cJSON_Delete(b);

    t.ack_ret = true;
    TCHECK(task_com_log_ack_prev(0xABCD, NULL) && t.ack_boot == 0xABCD, "log_ack_prev forwards the boot id");
    t.ack_ret = false;
    TCHECK(!task_com_log_ack_prev(1, NULL), "log_ack_prev returns the logging verdict");
}

static void test_history_batch(void)
{
    reset();
    t.log_stats.ulBootId = 0x1234;
    t.hist_n = 3;
    g_mock_time_us = 98765432100LL;
    cJSON *b = cJSON_CreateObject();
    task_com_fill_history_batch(b, 400, 50, NULL);
    TCHECK(t.hist_since_seen == 400 && t.hist_max_seen == 50, "history_read: cursor and limit forwarded");
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(b, "boot_id")) == 0x1234 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "now_ms")) == 98765432 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "sample_interval_ms")) == 1000,
           "history_batch: boot_id, uptime anchor, interval");
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(b, "next_seq")) == 501 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "first_seq_available")) == 401 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "overwritten")) == 400 &&
           cJSON_GetNumberValue(cJSON_GetObjectItem(b, "high_watermark")) == 100, "history_batch: ring metadata");
    const cJSON *rows = cJSON_GetObjectItem(b, "samples");
    const cJSON *row = cJSON_GetArrayItem(rows, 2);
    TCHECK(cJSON_GetArraySize(rows) == 3 && cJSON_GetArraySize(row) == 4 &&
           cJSON_GetNumberValue(cJSON_GetArrayItem(row, 0)) == 403 &&
           cJSON_GetNumberValue(cJSON_GetArrayItem(row, 1)) == 3000 &&
           cJSON_GetNumberValue(cJSON_GetArrayItem(row, 2)) == 2502 &&
           cJSON_GetNumberValue(cJSON_GetArrayItem(row, 3)) == 1, "sample rows [seq, ts_ms, mbar, status]");
    cJSON_Delete(b);

    t.hist_n = 1000;
    b = cJSON_CreateObject();
    task_com_fill_history_batch(b, 0, 0xFFFFFFFFu, NULL);
    char *txt = cJSON_PrintUnformatted(b);
    TCHECK(t.hist_max_seen == FP_HISTORY_MAX_SAMPLES &&
           cJSON_GetArraySize(cJSON_GetObjectItem(b, "samples")) == FP_HISTORY_MAX_SAMPLES,
           "max_samples clamped to %d (%u bytes)", FP_HISTORY_MAX_SAMPLES, (unsigned)strlen(txt));
    free(txt);
    cJSON_Delete(b);
    b = cJSON_CreateObject();
    task_com_fill_history_batch(b, 0, 0, NULL);
    TCHECK(cJSON_GetArraySize(cJSON_GetObjectItem(b, "samples")) == 0 && cJSON_HasObjectItem(b, "next_seq"),
           "max_samples 0: metadata only");
    cJSON_Delete(b);

    /* Uptime beyond 49.7 days: now_ms wraps like the 32-bit sample timestamps. */
    g_mock_time_us = (int64_t)4294967296000LL + 5000;
    b = cJSON_CreateObject();
    task_com_fill_history_batch(b, 0, 1, NULL);
    TCHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(b, "now_ms")) == 5, "now_ms wraps at 2^32 ms");
    cJSON_Delete(b);
    g_mock_time_us = 1000000;
}

static void test_start_and_callbacks(void)
{
    reset();
    mock_net_reset();

    /* Unprovisioned server datapoint: complete factory fallback (host AND port). */
    DP_REF(Network_Server)[0] = '\0';
    DP_REF(Network_Server_Port) = 8010;
    task_com_alive_hook_set(NULL);
    TCHECK(task_com_start(), "task_com_start succeeds");
    TCHECK(g_mn.task_n == 1 && !strcmp(g_mn.tasks[0].name, "com_starter") && g_mn.tasks[0].prio == 5 &&
           g_mn.tasks[0].core == 1, "starter task 'com_starter', priority 5, core 1");
    TCHECK(t.wlan_cb != NULL, "WLAN state observer registered");
    TCHECK(t.start_calls == 0, "protocol component is not started from task_com_start itself");

    /* WLAN not yet connected: the starter task just waits. */
    mock_task_run(0);
    TCHECK(t.start_calls == 0, "no WLAN: protocol component not started");
    t.wlan_cb(WLAN_CONNECTING, NULL);
    mock_task_run(0);
    TCHECK(t.start_calls == 0, "CONNECTING does not start the component");

    /* First attempt fails (out of memory): the next CONNECTED retries. */
    t.start_ret = false;
    t.wlan_cb(WLAN_CONNECTED, NULL);
    mock_task_run(0);
    TCHECK(t.start_calls == 1, "CONNECTED wakes the starter task");
    t.start_ret = true;
    t.wlan_cb(WLAN_CONNECTED, NULL);
    mock_task_run(0);
    TCHECK(t.start_calls == 2, "failed start is retried on the next CONNECTED");
    t.wlan_cb(WLAN_CONNECTED, NULL);
    t.wlan_cb(WLAN_CONNECTED, NULL);
    mock_task_run(0);
    TCHECK(t.start_calls == 2, "started once per boot: later reconnects are left to the component");

    const fp_config_t *c = t.cfg;
    TCHECK(c && !strcmp(c->server_host, "factory.host") && c->server_port == 4443,
           "empty Network_Server: factory host AND factory port (stale NVS port ignored)");
    TCHECK(!strcmp(c->server_path, "/ws"), "path /ws");
    TCHECK(!strcmp(c->device_id, "esp32-0000000c0ffe") && !strcmp(c->serial, "0000000000C0FFEE"),
           "identity: device_id, serial as 16 hex digits");
    TCHECK(!strcmp(c->bearer_token, "bearer-xyz") && !strcmp(c->auth_kid, "1") &&
           c->auth_key == s_stFc.hmac_key && c->auth_key_len == 32, "bearer + HMAC key/kid from factory_config");
    TCHECK(!strcmp(c->fw_version, "9.8.7-host") && !strcmp(c->hw_rev, "esp32s3"),
           "fw version from the app descriptor; legacy hw_rev without a factory partition");
    TCHECK(!strcmp(c->ca_pem, "EMB-CA") && !strcmp(c->client_cert_pem, "EMB-CERT") &&
           !strcmp(c->client_key_pem, "EMB-KEY"), "TLS material wired (CA pinning + client certificate)");
    TCHECK(c->heartbeat_s == 30 && c->report_s == 10, "30 s heartbeat / 10 s report");

    /* ---- callbacks as the protocol component invokes them ------------------- */
    c->on_ready(NULL);
    TCHECK(g_stub.publish_count[EVT_SESSION_READY] == 1 && t.power_notes == 1,
           "on_ready: EVT_SESSION_READY + power activity");
    c->on_session_lost(NULL);
    TCHECK(g_stub.publish_count[EVT_SESSION_LOST] == 1, "on_session_lost: EVT_SESSION_LOST");

    c->on_alive(NULL);
    TCHECK(t.alive_calls == 0, "on_alive without a hook: no crash");
    task_com_alive_hook_set(alive_hook);
    c->on_alive(NULL);
    TCHECK(t.alive_calls == 1, "on_alive forwards to the injected hook");

    t.pump_state = PM_STATE_FAULT;
    TCHECK(c->fault_active(NULL), "fault_active: true while a pump fault is latched");
    t.pump_state = (pm_state_t)0;
    TCHECK(!c->fault_active(NULL), "fault_active: false otherwise");

    cJSON *msg = cJSON_Parse("{\"command\":\"set_state\",\"target_state\":\"On\"}");
    cJSON *res = cJSON_CreateObject();
    int notes = t.power_notes;
    c->on_command(msg, res, NULL);
    TCHECK(t.power_notes == notes + 1 && t.map_calls == 1 && !strcmp(res_str(res, "status"), "applied"),
           "cloud on_command: power activity + shared logic");
    cJSON_Delete(msg); cJSON_Delete(res);

    cJSON *dp = cJSON_Parse("{\"Fon_Report_Interval\":15}");
    res = cJSON_CreateObject();
    c->on_dp_write(dp, res, NULL);
    TCHECK(t.power_notes == notes + 2 && DP_REF(Fon_Report_Interval) == 15, "cloud on_dp_write: power activity + applied");
    cJSON_Delete(dp); cJSON_Delete(res);

    c->on_ota(NULL, NULL);
    TCHECK(t.ota_calls == 1, "on_ota hands over to ota_start");

    /* Snapshots: only a NAMED read counts as server activity. */
    notes = t.power_notes;
    cJSON *out = cJSON_CreateObject();
    c->fill_snapshot(out, NULL, NULL);
    int nFull = cJSON_GetArraySize(out);
    TCHECK(nFull > 10 && t.power_notes == notes, "periodic full snapshot: no power activity");
    cJSON_Delete(out);
    out = cJSON_CreateObject();
    cJSON *names = cJSON_Parse("[]");
    c->fill_snapshot(out, names, NULL);
    TCHECK(cJSON_GetArraySize(out) == nFull && t.power_notes == notes, "empty names: full snapshot, no activity");
    cJSON_Delete(names); cJSON_Delete(out);
    out = cJSON_CreateObject();
    names = cJSON_Parse("[\"Fon_Report_Interval\",\"Bogus\"]");
    c->fill_snapshot(out, names, NULL);
    TCHECK(cJSON_GetArraySize(out) == 1 && t.power_notes == notes + 1,
           "named read: only the known names, counts as activity");
    cJSON_Delete(names); cJSON_Delete(out);
    out = cJSON_CreateObject();
    names = cJSON_Parse("{\"a\":1}");
    c->fill_snapshot(out, names, NULL);
    TCHECK(cJSON_GetArraySize(out) == nFull, "names that is not an array: full snapshot");
    cJSON_Delete(names); cJSON_Delete(out);

    /* On-change report after a full one: only what moved. */
    out = cJSON_CreateObject();
    c->fill_snapshot(out, NULL, NULL);
    cJSON_Delete(out);
    out = cJSON_CreateObject();
    TCHECK(c->fill_changes(out, NULL) == 0, "fill_changes right after a full report: nothing");
    cJSON_Delete(out);
    DP_REF(Fon_Relay_Output) = !DP_REF(Fon_Relay_Output);
    out = cJSON_CreateObject();
    TCHECK(c->fill_changes(out, NULL) == 1 && cJSON_HasObjectItem(out, "Fon_Relay_Output"),
           "fill_changes reports the flipped relay state");
    cJSON_Delete(out);

    /* ---- configuration variants --------------------------------------------------- */
    reset();
    mock_net_reset();
    strcpy(DP_REF(Network_Server), "pi002.lab.example");
    DP_REF(Network_Server_Port) = 8443;
    s_stFc.from_factory = true;
    t.wlan_up = true;                    /* WLAN already connected at start */
    TCHECK(task_com_start(), "second configuration: start ok");
    s_stFc.from_factory = false;
    mock_task_run(0);
    TCHECK(t.start_calls == 0, "(component already started in this process: no second start)");
    /* s_stCfg is filled before the start: inspect it through the first pointer. */
    TCHECK(!strcmp(c->server_host, "pi002.lab.example") && c->server_port == 8443,
           "provisioned Network_Server / port are used");
    TCHECK(!strcmp(c->hw_rev, "rev-1.1"), "factory-provisioned device reports its real hw_rev");
    DP_REF(Network_Server_Port) = 0;
    mock_net_reset();
    task_com_start();
    TCHECK(c->server_port == 4443, "provisioned host with port 0: factory port");

    /* Resource failures are reported to main (fatal init step). */
    mock_net_reset();
    g_mn.task_create_ret = pdFALSE;
    TCHECK(!task_com_start(), "starter task cannot be created: false");
}

int main(void)
{
    stub_reset();
    mock_net_reset();
    dp_init(NULL);
    test_tls_getters();
    test_apply_command();
    test_apply_dp_write();
    test_log_batch();
    test_history_batch();
    test_start_and_callbacks();
    return tcheck_summary("task_com");
}
