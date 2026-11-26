// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "task_com.h"
#include "scripting.h"
#include "script_proto.h"
#include "factory_config.h"
#include "ota_task.h"
#include "wlan_com.h"
#include "command.h"
#include "network_config.h"
#include "link_quality.h"
#include "power_mgmt.h"
#include "pump_task.h"
#include "datapoints.h"
#include "event_manager.h"
#include "logging.h"
#include "pressure_history.h"
#include "debug.h"
#include "fountain_proto.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_app_desc.h"
#include "esp_timer.h"

#define TAG "task_com"

/* =============================================================
 * task_com — binding to the reusable component
 * `clientside_protocol` (Fountain v2.2). The component runs
 * WebSocket, handshake/negotiation, HMAC auth (scope=control),
 * heartbeat/dp_report and the dispatching. This module provides
 * only the integration callbacks (datapoints/commands/OTA) and
 * starts the component as soon as WLAN is connected.
 *
 * Structure / contexts:
 *   - cb_* callbacks run INSIDE the protocol component: snapshot/
 *     command/dp_write/ota/log/history callbacks in the WS client
 *     task while fp_task's session mutex is held (never call back
 *     into fountain_proto_* APIs that take that mutex from there);
 *     on_alive/on_session_lost in the fp_task supervisor task.
 *   - task_com_apply_* / task_com_fill_* are the SHARED application
 *     logic, also used by local_protocol (local WSS maintenance
 *     session, worker task) and canopen_task (SDO writes, CAN task).
 *   - com_starter_task waits for the WLAN state callback and starts
 *     the component once per boot (s_bStarted; a later WLAN loss is
 *     handled by the component's own reconnect, never restarted).
 * Upstream: main_init (task_com_start, task_com_alive_hook_set).
 * Downstream: datapoints, command, ota_task, network_config,
 *   link_quality, logging, pressure_history, power_mgmt, events.
 * ============================================================= */

/* --- Device identity ---------------------------------------------------------
 * Serienfertigung: serial, device_id, bearer, HMAC key/kid, server fallback
 * and (in production images) the client certificate come from factory_config
 * (factory NVS partition). Without a factory partition, factory_config
 * provides the legacy testbed identity as compiled-in fallback — the wire
 * behaviour is byte-identical to the previous hardcoded values. */

/* TLS material, generated into src/certs_gen.c from src/certs/ (testbed PKI
 * ../DO_NOT_COMMIT/CA) by tools/ensure_network_json.py. Empty strings when
 * the PKI files are absent (or in esp32s3_prod builds, which strip the
 * per-device client material) -> factory partition or plaintext fallback. */
extern const char g_tls_ca_pem[];
extern const char g_tls_client_cert_pem[];
extern const char g_tls_client_key_pem[];

/* Also used by ota_task.c for the https firmware download. Client material is
 * factory-first: a provisioned device uses its own certificate; the embedded
 * PEMs remain as testbed/legacy fallback. The CA is common to all devices
 * and stays embedded. */
/* task_com_tls_ca_get — embedded server CA (PEM) or NULL (plaintext fallback).
 *
 * Called by: task_com_start (fp_config ca_pem -> wss://), ota_run (https CA
 *            pinning), local_server server_start (client-cert verification CA)
 */
const char *task_com_tls_ca_get(void)          { return g_tls_ca_pem[0]          ? g_tls_ca_pem          : NULL; }
/* task_com_tls_client_cert_get — device certificate: factory partition first,
 * embedded g_tls_client_cert_pem second, NULL when neither exists.
 *
 * Called by: task_com_start (mutual TLS), ota_run, local_server server_start
 *            (the same combined cert also serves as the local WSS server cert)
 * Related: factory_config_t.client_cert, tools/ensure_network_json.py
 */
const char *task_com_tls_client_cert_get(void)
{
    const factory_config_t *fc = factory_config_get();
    if (fc->client_cert) return fc->client_cert;
    return g_tls_client_cert_pem[0] ? g_tls_client_cert_pem : NULL;
}
/* task_com_tls_client_key_get — private key matching task_com_tls_client_cert_get.
 *
 * Same precedence (factory, then embedded, then NULL). Callers as above.
 */
const char *task_com_tls_client_key_get(void)
{
    const factory_config_t *fc = factory_config_get();
    if (fc->client_key) return fc->client_key;
    return g_tls_client_key_pem[0] ? g_tls_client_key_pem : NULL;
}

#define SERVER_PATH "/ws"

static fp_config_t s_stCfg;          /* long-lived — referenced by the component */
/* s_bStarted: fountain_proto_start() result; the component is started at most
 * once per boot (set in com_starter_task, read in com_wlan_state_handle). */
static bool        s_bStarted = false;

/* ----- Integration callbacks -------------------------------------------- */

/* cb_fill_snapshot — fp_config_t.fill_snapshot: build the dp_report body.
 *
 * Runs in the WS client task (dp_read reply) or the fp_task supervisor task
 * (periodic report), under the session mutex. A NAMED dp_read counts as server
 * activity for power_mgmt; the periodic full report does not. dp_report_full
 * resets the on-change baseline used by cb_fill_changes.
 * Called by: fp_session dp_report_send_names (dp_read / periodic dp_report)
 * Calls: dp_refresh, dp_read_into, dp_report_full, power_mgmt_activity_note
 * Related: local_protocol cb_local_fill_snapshot (uses dp_report_full_noreset)
 */
static void cb_fill_snapshot(cJSON *dp_out, const cJSON *names, void *user)
{
    (void)user;
    /* A NAMED dp_read is an active server request (the periodic report and
     * the full-snapshot variant pass names == NULL/empty). */
    const bool bNamed = names && cJSON_IsArray(names) && cJSON_GetArraySize(names) > 0;
    if (bNamed) power_mgmt_activity_note();
    dp_refresh();
    if (bNamed)
        dp_read_into(names, dp_out, NULL);
    else
        dp_report_full(dp_out);
}

/* Verified command -> existing command module (COMMAND/FACADE).
 * Gemeinsame Anwendungslogik OHNE power_mgmt_activity_note — so kann die
 * lokale Wartungs-Session (local_protocol) exakt dieselbe Semantik nutzen,
 * ohne das Geraet im HIGH-Power-Modus festzuhalten (Cloud-Wrapper unten). */
/* task_com_apply_command — execute a verified protocol command, fill the result.
 *
 * Reads command/target_state/duration_steps from the message. "link_fault" is
 * handled here (network-layer test command -> link_quality_test_poor_set);
 * script_put / script_get go to script_proto_command (scripting component);
 * everything else is mapped by command_protocol_map and run by command_execute
 * (set_state On/Off/Auto/Manual, turn_on_duration, restart, reboot, wd_fault).
 * result_out gets status "applied", or "rejected" with error "unknown_command"
 * (not mappable) / "not_permitted" (device logic refused, e.g. latched fault).
 * No power_mgmt note (shared with the local maintenance session).
 * Called by: cb_on_command (cloud), local_protocol cb_local_on_command
 * Calls: script_proto_command, command_protocol_map, command_execute, link_quality_test_poor_set
 * Related: fp_session handle_command (wraps the result into command_result)
 */
void task_com_apply_command(const cJSON *cmd_msg, cJSON *result_out)
{
    const cJSON *pCmd  = cJSON_GetObjectItemCaseSensitive(cmd_msg, "command");
    const cJSON *pTgt  = cJSON_GetObjectItemCaseSensitive(cmd_msg, "target_state");
    const cJSON *pDur  = cJSON_GetObjectItemCaseSensitive(cmd_msg, "duration_steps");
    const char *pstrCmd = cJSON_IsString(pCmd) ? pCmd->valuestring : NULL;
    const char *pstrTgt = cJSON_IsString(pTgt) ? pTgt->valuestring : NULL;
    /* Clamp before narrowing: converting a negative or > UINT32_MAX double is
     * undefined behaviour (the result differs between host and target). */
    uint32_t    ulSteps = 0;
    if (cJSON_IsNumber(pDur) && pDur->valuedouble > 0.0)
        ulSteps = pDur->valuedouble >= 4294967295.0 ? UINT32_MAX
                                                    : (uint32_t)pDur->valuedouble;

    /* Network-layer test command (intercepted HERE, not in the device
     * command module — the device layer must not know link_quality):
     * link_fault forces POOR for <duration_steps> seconds. */
    if (pstrCmd && strcmp(pstrCmd, "link_fault") == 0) {
        link_quality_test_poor_set(ulSteps ? ulSteps : 60);
        cJSON_AddStringToObject(result_out, "status", "applied");
        return;
    }

    /* Script transfer (scripting component): script_put chunks / script_get,
     * same entry for cloud and local — the handler fills the result itself. */
    if (script_proto_command(pstrCmd, cmd_msg, result_out)) return;

    command_t        stCmd;
    command_result_t stRes;
    /* Fehlerursache unterscheiden (frueher war alles "unknown_command" —
     * irrefuehrend, wenn ein BEKANNTES Kommando nur an der Geraetelogik
     * scheitert, z. B. manuelles Einschalten bei gelatchtem Pumpen-Fault). */
    if (!pstrCmd || !command_protocol_map(pstrCmd, pstrTgt, ulSteps, &stCmd)) {
        cJSON_AddStringToObject(result_out, "status", "rejected");
        cJSON_AddStringToObject(result_out, "error", "unknown_command");
    } else if (!command_execute(&stCmd, &stRes) || !stRes.bOk) {
        cJSON_AddStringToObject(result_out, "status", "rejected");
        cJSON_AddStringToObject(result_out, "error", "not_permitted");
    } else {
        cJSON_AddStringToObject(result_out, "status", "applied");
    }
}

/* cb_on_command — fp_config_t.on_command (cloud): activity note + shared logic.
 *
 * WS client task, session mutex held (MAC + anti-replay already verified by
 * fp_session verify_s2c).
 * Called by: fp_session handle_command
 * Calls: power_mgmt_activity_note, task_com_apply_command
 */
static void cb_on_command(const cJSON *cmd_msg, cJSON *result_out, void *user)
{
    (void)user;
    power_mgmt_activity_note();
    task_com_apply_command(cmd_msg, result_out);
}

static void log_command_handle(uint8_t ucCmd);

/* strip_u8 — remove a command point from the batch copy, return its value.
 *
 * Command points (Network_Save, Log_Command, Script_Command) are VOLATILE
 * and live outside the NVS region; they are executed by task_com_apply_dp_write
 * instead of dp_write_batch. true when the key was present AND numeric.
 * A value outside 0..255 is delivered as 255 (no valid action of any command
 * point): the plain narrowing cast would alias e.g. 257 to action 1, and
 * these points bypass the min/max validation of dp_write_batch.
 * Called by: task_com_apply_dp_write
 */
static bool strip_u8(cJSON *batch, const char *name, uint8_t *out)
{
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(batch, name);
    if (!p) return false;
    const bool bNum = cJSON_IsNumber(p);
    if (bNum)
        *out = (p->valuedouble >= 0.0 && p->valuedouble <= 255.0)
                   ? (uint8_t)p->valuedouble : 255;
    cJSON_DeleteItemFromObjectCaseSensitive(batch, name);
    return bNum;
}

/* reject — "rejected" + error code into the result, free the per-key errors. */
static void reject(cJSON *result_out, cJSON *errs, const char *err)
{
    cJSON_AddStringToObject(result_out, "status", "rejected");
    cJSON_AddStringToObject(result_out, "error", err);
    cJSON_Delete(errs);
}

/* task_com_apply_dp_write — apply a verified dp_write batch, fill the result.
 *
 * Works on a duplicate of `dp`: strips the command points Network_Save (kept
 * aside, executed AFTER the batch via network_config_save_handle) and
 * Log_Command (executed immediately via log_command_handle), then runs the
 * atomic dp_write_batch. Result: "applied" + readback of the written keys and
 * EVT_DP_WRITTEN (count = keys in the original message), or "rejected" with the
 * per-key errors object (ownership moves into result_out). A RAM-only apply
 * (NVS save failed) adds warning "nvs_save_failed" + LOG_EVT_NVS_SAVE_FAIL; an
 * invalid Network_Save value rejects with "invalid_network_save".
 * Contexts: WS client task (cloud, session mutex held), local_server worker
 * (local session), CANopen task (SDO write path). No power_mgmt note.
 * Called by: cb_on_dp_write, local_protocol cb_local_on_dp_write, canopen_task
 * Calls: dp_write_batch, dp_read_into, network_config_save_handle,
 *        log_command_handle, event_manager_publish
 * Related: fp_session handle_dp_write -> dp_write_result envelope
 */
void task_com_apply_dp_write(const cJSON *dp, cJSON *result_out)
{
    /* A dp_write without (or with a non-object) "dp" must be rejected here:
     * further down the readback loop walks dp->child, which crashed with a
     * LoadProhibited on a signed but malformed frame (found 2026-11-04). */
    if (!cJSON_IsObject(dp)) {
        cJSON_AddStringToObject(result_out, "status", "rejected");
        cJSON *pErrs0 = cJSON_AddObjectToObject(result_out, "errors");
        cJSON_AddStringToObject(pErrs0, "_", "missing_dp");
        return;
    }
    uint8_t ucSave = 0, ucLogCmd = 0, ucScriptCmd = 0;
    cJSON  *pBatch = cJSON_Duplicate(dp, true);
    strip_u8(pBatch, "Network_Save", &ucSave);           /* executed AFTER the batch */
    if (strip_u8(pBatch, "Log_Command", &ucLogCmd))      /* executed immediately */
        log_command_handle(ucLogCmd);
    /* Script_Command (scripting component): executed AFTER the batch like
     * Network_Save, so "Script_Autostart + Script_Command" in one message is
     * consistent. A failed command rejects with its reason. */
    const bool bScriptCmd = strip_u8(pBatch, "Script_Command", &ucScriptCmd);

    cJSON *pErrs = cJSON_CreateObject();
    bool bPersisted = true;
    bool bOk = dp_write_batch(pBatch, pErrs, &bPersisted);
    cJSON_Delete(pBatch);
    if (bOk && !bPersisted) {
        /* Applied in RAM, but the NVS save failed — the server must not
         * mistake this for a durable change. */
        cJSON_AddStringToObject(result_out, "warning", "nvs_save_failed");
        LOG_EMIT0(LOG_LEVEL_ERROR, LOG_MOD_SYSTEM, LOG_EVT_NVS_SAVE_FAIL,
                  "dp config in RAM only");
    }

    if (bOk && ucSave != 0) {
        if (!network_config_save_handle(ucSave)) {
            reject(result_out, pErrs, "invalid_network_save");
            return;
        }
        cJSON_AddNumberToObject(result_out, "network_save", ucSave);
    }
    if (bOk && bScriptCmd) {
        const char *pstrErr = NULL;
        if (!scripting_command(ucScriptCmd, &pstrErr)) {
            reject(result_out, pErrs, pstrErr ? pstrErr : "script_failed");
            return;
        }
        cJSON_AddNumberToObject(result_out, "script_command", ucScriptCmd);
    }
    if (bOk && cJSON_GetArraySize(pErrs) == 0) {
        uint8_t ucCount = (uint8_t)cJSON_GetArraySize(dp);
        event_manager_publish(EVT_DP_WRITTEN, &ucCount, sizeof(ucCount));
        cJSON_AddStringToObject(result_out, "status", "applied");
        cJSON_Delete(pErrs);
        /* Readback of the written keys -> round-trip verifiable server-side. */
        cJSON *pNames = cJSON_CreateArray();
        for (const cJSON *it = dp->child; it; it = it->next)
            if (it->string) cJSON_AddItemToArray(pNames, cJSON_CreateString(it->string));
        cJSON *pRb = cJSON_AddObjectToObject(result_out, "readback");
        dp_read_into(pNames, pRb, NULL);
        cJSON_Delete(pNames);
    } else {
        cJSON_AddStringToObject(result_out, "status", "rejected");
        cJSON_AddItemToObject(result_out, "errors", pErrs);  /* takes ownership of pErrs */
    }
}

/* cb_on_dp_write — fp_config_t.on_dp_write (cloud): activity note + shared logic.
 *
 * WS client task, session mutex held, message already verified.
 * Called by: fp_session handle_dp_write
 * Calls: power_mgmt_activity_note, task_com_apply_dp_write
 */
static void cb_on_dp_write(const cJSON *dp, cJSON *result_out, void *user)
{
    (void)user;
    power_mgmt_activity_note();
    task_com_apply_dp_write(dp, result_out);
}

/* cb_on_ota — fp_config_t.on_ota: hand a verified ota_available to ota_task.
 *
 * WS client task, session mutex held — ota_start must return quickly (it only
 * copies the job and spawns the OTA task).
 * Called by: fp_session (FP_MSG_OTA_AVAILABLE after verify_s2c)
 * Calls: ota_start
 */
static void cb_on_ota(const cJSON *ota_msg, void *user)
{
    (void)user;
    ota_start(ota_msg);
}

/* cb_fault_active — fp_config_t.fault_active: is a pump fault latched?
 *
 * Feeds heartbeat.fault_active (server device state / web UI). Lock-free
 * snapshot read via pump_state_get(); runs in the fp_task 1-s tick.
 * Called by: fp_session_heartbeat_send (via cfg->fault_active)
 * Calls: pump_state_get
 * Related: Fon_Current_State (5 = Failure), EVT_PUMP_FAULT, device_alert
 */
static bool cb_fault_active(void *user)
{
    (void)user;
    return pump_state_get() == PM_STATE_FAULT;
}

/* On-change report source: VOLATILE points that flipped (bool/enum) or
 * moved past their deadband (F32) since the last report — activates the
 * dp_report_changes machinery that existed unused until now. */
/* cb_fill_changes — fp_config_t.fill_changes: changed VOLATILE points only.
 *
 * fp_task supervisor task, once per second between full reports; returns the
 * count (0 = nothing sent). Updates the on-change baseline for reported points.
 * Called by: fp_session_dp_changes_send
 * Calls: dp_report_changes
 * Related: dp_list.def deadband column; cb_fill_snapshot resets the baseline
 */
static int cb_fill_changes(cJSON *dp_out, void *user)
{
    (void)user;
    return dp_report_changes(dp_out);
}

static void (*s_pfnAliveHook)(void);   /* main feeds WD_SESSION */
/* task_com_alive_hook_set — inject the session-progress hook (DI from main).
 *
 * Called by: main_init (glue_wd_session_alive -> wd_heartbeat(WD_CH_SESSION))
 * Related: cb_on_alive
 */
void task_com_alive_hook_set(void (*pfnAlive)(void)) { s_pfnAliveHook = pfnAlive; }

/* cb_on_alive — fp_config_t.on_alive: forward session progress to the hook.
 *
 * fp_task supervisor task, once per second while frames actually leave the
 * device (progress anchor, see fp_task.c s_tx_ok_count).
 * Called by: fp_task task_fn
 * Calls: s_pfnAliveHook (main glue_wd_session_alive)
 * Related: watchdog channel WD_CH_SESSION (180-s deadline)
 */
static void cb_on_alive(void *user)
{
    (void)user;
    if (s_pfnAliveHook) s_pfnAliveHook();
}

/* log_read/log_read_prev -> log_batch body from the logging component.
 * Records go compact on the wire: {s,u,ev,mod,lvl,a[],t}.
 * LOG_BATCH_BYTE_BUDGET: hard cap on the SERIALIZED size — a full ring of
 * long-text records at 64/128 records blew past the server's former 8-KiB
 * websocket frame limit, which killed the connection on every first poll
 * (endless session loop, found live 2026-07-09). Fewer records per batch
 * are always legal: the server keeps polling via since_seq. */
#define LOG_BATCH_MAX FP_LOG_BATCH_MAX_RECORDS
#define LOG_BATCH_BYTE_BUDGET       24000
/* On a POOR link small frames have drastically better odds against packet
 * loss — the server simply re-polls more often via since_seq (§B2). */
#define LOG_BATCH_BYTE_BUDGET_POOR   4000
/* Oeffentlich, damit die lokale Wartungs-Session dieselbe Log-Pull-Logik
 * nutzt (kein Cloud-spezifischer Zustand). Signatur = fp_config-Callback. */
/* task_com_fill_log_batch — fp_config_t.fill_log_batch: build a log_batch body.
 *
 * prev_boot=false: records with seq > since_seq from the RAM ring
 * (logging_read_since) plus boot_id/first_seq_available/next_seq/dropped_count/
 * overflow. prev_boot=true: the flash tier's previous-boot slot
 * (logging_read_previous_boot, same since_seq cursor: repeat with the last
 * record's seq until the batch is empty) plus boot_id/available. Records are serialised
 * compactly as {s,u,ev,mod,lvl,a[],t}; the loop stops once the estimated frame
 * size exceeds the byte budget (24 000 B, 4 000 B on a POOR link) — the server
 * re-polls via since_seq. Scratch records live on the heap (up to 128 x ~88 B).
 * Contexts: WS client task (cloud log_read) or local_server worker (local).
 * Called by: fp_session handle_log_read (cloud + local sessions)
 * Calls: logging_read_since, logging_read_previous_boot, logging_stats_get,
 *        link_quality_poor_get
 * Related: task_com_log_ack_prev, Log_* datapoints mirrored in main_monitor_cycle
 */
void task_com_fill_log_batch(cJSON *body_out, uint32_t since_seq,
                             uint8_t min_level, uint16_t max_records,
                             bool prev_boot, void *user)
{
    (void)user;
    if (max_records > LOG_BATCH_MAX) max_records = LOG_BATCH_MAX;

    /* Heap, not stack: 128 records ≈ 11 KB (task stack is 4-6 KB). */
    log_record_t *pstRecs = malloc(sizeof(log_record_t) * max_records);
    size_t szN = 0;
    log_stats_t stStats;

    if (prev_boot) {
        uint32_t ulPrevBoot = 0;
        bool bAvail = logging_previous_boot_available(&ulPrevBoot);
        szN = (bAvail && pstRecs)
                  ? logging_read_previous_boot(since_seq, (log_level_t)min_level,
                                               pstRecs, max_records) : 0;
        logging_stats_get(&stStats);
        cJSON_AddNumberToObject(body_out, "boot_id", ulPrevBoot);
        cJSON_AddBoolToObject(body_out, "available", bAvail);
    } else {
        szN = pstRecs ? logging_read_since(since_seq, (log_level_t)min_level,
                                           pstRecs, max_records, &stStats)
                      : (logging_stats_get(&stStats), 0);
        cJSON_AddNumberToObject(body_out, "boot_id", stStats.ulBootId);
        cJSON_AddNumberToObject(body_out, "first_seq_available",
                                stStats.ulFirstSeqAvailable);
        cJSON_AddNumberToObject(body_out, "next_seq", stStats.ulNextSeq);
        cJSON_AddNumberToObject(body_out, "dropped_count", stStats.ulDropped);
        /* Overflow: the server's read position fell out of the ring. */
        bool bOverflow = since_seq + 1 < stStats.ulFirstSeqAvailable;
        cJSON_AddBoolToObject(body_out, "overflow", bOverflow);
    }

    cJSON *pRecords = cJSON_AddArrayToObject(body_out, "records");
    size_t szBudget = link_quality_poor_get() ? LOG_BATCH_BYTE_BUDGET_POOR
                                              : LOG_BATCH_BYTE_BUDGET;
    size_t szBytes = 0;
    for (size_t i = 0; pstRecs && i < szN; i++) {
        const log_record_t *r = &pstRecs[i];
        /* Serialized-size estimate; stop before the frame gets oversized
         * (the server re-polls the remainder via since_seq). */
        szBytes += 64 + strlen(r->strText) + (size_t)r->ucArgc * 12;
        if (szBytes > szBudget) break;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "s",   r->ulSeq);
        cJSON_AddNumberToObject(o, "u",   r->ulUptimeMs);
        cJSON_AddNumberToObject(o, "ev",  r->usEventId);
        cJSON_AddNumberToObject(o, "mod", r->ucModuleId);
        cJSON_AddNumberToObject(o, "lvl", r->ucLevel);
        if (r->ucArgc) {
            cJSON *a = cJSON_AddArrayToObject(o, "a");
            for (uint8_t k = 0; k < r->ucArgc; k++)
                cJSON_AddItemToArray(a, cJSON_CreateNumber(r->aslArgs[k]));
        }
        if (r->strText[0]) cJSON_AddStringToObject(o, "t", r->strText);
        cJSON_AddItemToArray(pRecords, o);
    }
    free(pstRecs);
}

/* task_com_log_ack_prev — fp_config_t.on_log_ack_prev: release the prev-boot slot.
 *
 * Returns the logging component's verdict (false if boot_id does not match the
 * served slot); fp_session answers log_ack_result {ok}.
 * Called by: fp_session handle_log_ack_prev (cloud + local sessions)
 * Calls: logging_ack_previous_boot
 * Related: log_command_handle case 2 (same action via Log_Command)
 */
bool task_com_log_ack_prev(uint32_t boot_id, void *user)
{
    (void)user;
    return logging_ack_previous_boot(boot_id);
}

/* history_batch-Body (drucksensor_datenstruktur.md §22): Samples als kompakte
 * [seq,ts_ms,mbar,status]-Arrays, dazu Cursor-/Luecken-Metadaten. Nur ganze
 * Zahlen (cJSON-Reprint vs. MAC-Kanonisierung). now_ms = Geraete-Uptime als
 * Anker fuer die Wanduhr-Zuordnung des Servers; boot_id fuer Reboot-Erkennung
 * (Ring ist RAM-only). Cloud + lokale Wartungssession teilen diese Funktion. */
/* task_com_fill_history_batch — fp_config_t.fill_history_batch: history_batch body.
 *
 * Copies up to max_samples (cap FP_HISTORY_MAX_SAMPLES) samples with seq > since_seq from the
 * 1-Hz pressure ring into "samples" rows [seq, ts_ms, mbar, status] and adds
 * boot_id (from logging stats), now_ms (uptime anchor), sample_interval_ms,
 * next_seq, first_seq_available, overwritten, high_watermark. Heap scratch.
 * Called by: fp_session handle_history_read (cloud + local sessions)
 * Calls: pressure_history_read_since, pressure_history_stats_get, logging_stats_get
 * Related: pump_task (producer, pressure_history_add), server _poll_history
 */
void task_com_fill_history_batch(cJSON *body_out, uint32_t since_seq,
                                 uint32_t max_samples, void *user)
{
    (void)user;
    if (max_samples > FP_HISTORY_MAX_SAMPLES)   /* lokales 4-KB-Frame-Limit */
        max_samples = FP_HISTORY_MAX_SAMPLES;

    /* Wie beim Log-Pfad: Scratch auf dem Heap, nicht auf dem Task-Stack. */
    pressure_sample_t *pstSamples = malloc(sizeof(*pstSamples) * max_samples);
    pressure_history_stats_t stStats;
    size_t szN = 0;
    if (pstSamples)
        szN = pressure_history_read_since(since_seq, pstSamples, max_samples,
                                          &stStats);
    else
        pressure_history_stats_get(&stStats);

    log_stats_t stLog;
    logging_stats_get(&stLog);                  /* boot_id wiederverwenden */

    cJSON_AddNumberToObject(body_out, "boot_id", stLog.ulBootId);
    cJSON_AddNumberToObject(body_out, "now_ms",
                            (double)(uint32_t)(esp_timer_get_time() / 1000ULL));
    cJSON_AddNumberToObject(body_out, "sample_interval_ms",
                            PRESSURE_HISTORY_INTERVAL_MS);
    cJSON_AddNumberToObject(body_out, "next_seq", stStats.next_seq);
    cJSON_AddNumberToObject(body_out, "first_seq_available",
                            stStats.first_seq_available);
    cJSON_AddNumberToObject(body_out, "overwritten", stStats.overwritten);
    cJSON_AddNumberToObject(body_out, "high_watermark", stStats.high_watermark);

    cJSON *pSamples = cJSON_AddArrayToObject(body_out, "samples");
    for (size_t i = 0; i < szN; i++) {
        const pressure_sample_t *s = &pstSamples[i];
        cJSON *pRow = cJSON_CreateArray();
        cJSON_AddItemToArray(pRow, cJSON_CreateNumber(s->sequence));
        cJSON_AddItemToArray(pRow, cJSON_CreateNumber(s->timestamp_ms));
        cJSON_AddItemToArray(pRow, cJSON_CreateNumber(s->pressure_mbar));
        cJSON_AddItemToArray(pRow, cJSON_CreateNumber(s->status));
        cJSON_AddItemToArray(pSamples, pRow);
    }
    free(pstSamples);
}

/* Log_Command interception (like Network_Save): 1=clear ring, 2=ack prev
 * boot, 3=flush (repeat summaries + flash queue). */
/* log_command_handle — execute the volatile Log_Command point from a dp_write.
 *
 * 1 = clear the RAM ring (seq continues), 2 = acknowledge the previous-boot
 * flash slot (boot_id 0 = any), 3 = flush: close every open repeat run with
 * its summary and wait (<= 200 ms) for the flash writer — what reboot_task
 * does before esp_restart, here on demand before a log_read.
 * Called by: task_com_apply_dp_write (before the remaining batch is applied)
 * Calls: logging_clear_runtime, logging_ack_previous_boot, logging_flush
 */
static void log_command_handle(uint8_t ucCmd)
{
    switch (ucCmd) {
    case 1: logging_clear_runtime(); break;
    case 2: (void)logging_ack_previous_boot(0); break;
    case 3: logging_flush(200); break;
    default: break;
    }
}

/* cb_on_ready — fp_config_t.on_ready: session negotiated AND running.
 *
 * Fires on ota_none (WS client task, session mutex held) or from
 * fountain_proto_ota_failed_note (OTA task / WS task) when an OTA attempt ended
 * without reboot. Publishes EVT_SESSION_READY — consumed by main (trial
 * confirm + known-good backup, status LED, WD reboot brake), link_quality,
 * pump_task and the logging bridge — and keeps the device in HIGH power.
 * Called by: fp_session_message_handle (FP_MSG_OTA_NONE), fountain_proto_ota_failed_note
 * Calls: event_manager_publish, power_mgmt_activity_note
 * Related: cb_on_session_lost (edge counterpart)
 */
static void cb_on_ready(void *user)
{
    (void)user;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "protocol ready (negotiated, running)");
    event_manager_publish(EVT_SESSION_READY, NULL, 0);
    /* The known-good network backup (network_config_backup) subscribes to
     * EVT_SESSION_READY in main — no direct coupling here anymore. */
    power_mgmt_activity_note();          /* fresh session: stay HIGH for a while */
}

/* cb_on_session_lost — fp_config_t.on_session_lost: running -> not running edge.
 *
 * fp_task supervisor task (1-s poll). Publishes EVT_SESSION_LOST (link_quality
 * offline/drop metrics, status LED, pump_task, logging bridge).
 * Called by: fp_task task_fn
 * Calls: event_manager_publish
 */
static void cb_on_session_lost(void *user)
{
    (void)user;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "protocol session lost");
    event_manager_publish(EVT_SESSION_LOST, NULL, 0);
}

static SemaphoreHandle_t s_hWlanSem;   /* signals the starter: WLAN connected */

/* ----- WLAN gate -------------------------------------------------------------
 * IMPORTANT: This callback runs in the sys_evt task (small stack). Do NOT
 * call fountain_proto_start() here — it initializes WS client/mbedTLS/tasks
 * and blows the event task stack (stack overflow). Instead only wake the
 * starter task, which brings up the component in its own context. */
/* com_wlan_state_handle — wlan_com state observer: wake the starter on CONNECTED.
 *
 * sys_evt task context (via wlan_com set_state). Only gives the binary
 * semaphore while the component has not been started yet.
 * Called by: wlan_com set_state (registered via wlan_com_state_cb_set)
 * Related: com_starter_task, s_bStarted
 */
static void com_wlan_state_handle(wlan_state_t eSt, void *pvCtx)
{
    (void)pvCtx;
    if (eSt == WLAN_CONNECTED && !s_bStarted && s_hWlanSem)
        xSemaphoreGive(s_hWlanSem);
}

/* com_starter_task — "com_starter" FreeRTOS task (prio 5, core 1, 6 KiB).
 *
 * Blocks on s_hWlanSem; on the first WLAN connect calls fountain_proto_start()
 * (creates WS client, fp_tx and fp_task tasks — needs this stack, not sys_evt's).
 * Stays alive afterwards but idles forever (the component reconnects itself).
 * Called by: FreeRTOS (created in task_com_start)
 * Calls: fountain_proto_start
 * Related: com_wlan_state_handle (producer of the semaphore), s_stCfg
 */
static void com_starter_task(void *pvArg)
{
    (void)pvArg;
    for (;;) {
        if (xSemaphoreTake(s_hWlanSem, portMAX_DELAY) == pdTRUE && !s_bStarted) {
            s_bStarted = fountain_proto_start(&s_stCfg);
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "fountain_proto_start=%d", (int)s_bStarted);
        }
    }
}

/* task_com_start — build the long-lived fp_config_t and arm the WLAN-gated start.
 *
 * Fills s_stCfg once: server host/port (Network_Server/_Server_Port datapoints,
 * else the complete factory fallback), path "/ws", TLS material, wire identity
 * (device_id, serial as %016llX, bearer, HMAC kid/key from factory_config),
 * fw/hw version, 30-s heartbeat / 10-s report grid and all cb_* callbacks.
 * Creates the starter task + binary semaphore, registers the WLAN observer and
 * triggers immediately if WLAN is already connected. Returns false on
 * semaphore/task creation failure (fatal INIT_STEP in main).
 * Called by: main_init (after wlan_com_init/link_quality_init, before local_server_init)
 * Calls: factory_config_get, esp_app_get_description, task_com_tls_*_get,
 *        xTaskCreatePinnedToCore, wlan_com_state_cb_set, wlan_com_connected_get
 * Related: fp_config_t (fountain_proto.h), local_protocol local_cfg_get (the
 *          sibling config for local sessions)
 */
bool task_com_start(void)
{
    const esp_app_desc_t *pstAppDesc = esp_app_get_description();
    const factory_config_t *pstFc = factory_config_get();

    /* Fill the configuration once (long-lived). */
    /* Server address (IP or DNS name; lwIP resolves names at connect time)
     * from the NVS datapoints (network.json/provisioning), else the factory
     * fallback (factory partition or, without one, the legacy 192.168.1.12).
     * DP_REF returns long-lived storage in g_dp_store -> usable as const char*. */
    const char *pstrHost = DP_REF(Network_Server);
    uint16_t    usPort   = DP_REF(Network_Server_Port);
    if (pstrHost && pstrHost[0]) {
        s_stCfg.server_host = pstrHost;
        s_stCfg.server_port = usPort ? usPort : pstFc->server_port;
    } else {
        /* Empty host means: use the complete factory fallback.
         * This way legacy devices no longer keep using an old port left in NVS
         * (e.g. 8010) when the host was never provisioned. */
        s_stCfg.server_host = pstFc->server_host;
        s_stCfg.server_port = pstFc->server_port;
    }
    s_stCfg.server_path  = SERVER_PATH;
    /* TLS: CA pinning + mutual TLS via the factory/embedded device certificate.
     * With CA present the component speaks wss://; without -> ws:// (dev). */
    s_stCfg.ca_pem          = task_com_tls_ca_get();
    s_stCfg.client_cert_pem = task_com_tls_client_cert_get();
    s_stCfg.client_key_pem  = task_com_tls_client_key_get();
    /* Wire identity from factory_config — the SAME source main.c feeds into
     * Device_Serial_Number, so datapoint and envelope serial always match
     * (%016llX). All factory_config pointers are process-lifetime static. */
    static char s_acSerialHex[17];
    snprintf(s_acSerialHex, sizeof s_acSerialHex, "%016llX",
             (unsigned long long)pstFc->serial);
    s_stCfg.device_id    = pstFc->device_id;
    s_stCfg.serial       = s_acSerialHex;
    s_stCfg.bearer_token = pstFc->bearer;
    s_stCfg.auth_kid     = pstFc->hmac_kid;
    s_stCfg.auth_key     = pstFc->hmac_key;
    s_stCfg.auth_key_len = sizeof pstFc->hmac_key;
    s_stCfg.fw_version   = pstAppDesc->version;
    /* Legacy wire value "esp32s3" without a factory partition (byte-identical
     * hello/ota_check for the existing device); provisioned devices report
     * their real hardware revision. */
    s_stCfg.hw_rev       = pstFc->from_factory ? pstFc->hw_rev : "esp32s3";
    s_stCfg.heartbeat_s  = 30;
    s_stCfg.report_s     = 10;
    s_stCfg.fill_snapshot = cb_fill_snapshot;
    s_stCfg.on_command    = cb_on_command;
    s_stCfg.on_dp_write   = cb_on_dp_write;
    s_stCfg.on_ready      = cb_on_ready;
    s_stCfg.on_ota        = cb_on_ota;
    s_stCfg.fault_active  = cb_fault_active; /* heartbeat.fault_active     */
    s_stCfg.fill_log_batch  = task_com_fill_log_batch;   /* logging pull (WP 3) */
    s_stCfg.on_log_ack_prev = task_com_log_ack_prev;
    s_stCfg.fill_history_batch = task_com_fill_history_batch; /* Druck-Historie */
    s_stCfg.on_alive        = cb_on_alive;         /* WD_SESSION heartbeat */
    s_stCfg.on_session_lost = cb_on_session_lost;
    s_stCfg.fill_changes    = cb_fill_changes;     /* on-change dp_report  */
    s_stCfg.user          = NULL;

    /* Create starter task + signal, then couple to WLAN connect. This way the
     * protocol start runs outside the sys_evt task (enough stack). */
    s_hWlanSem = xSemaphoreCreateBinary();
    if (!s_hWlanSem) return false;
    if (xTaskCreatePinnedToCore(com_starter_task, "com_starter", 6144,
                                NULL, 5, NULL, 1) != pdPASS)
        return false;

    wlan_com_state_cb_set(com_wlan_state_handle, NULL);
    if (wlan_com_connected_get())
        xSemaphoreGive(s_hWlanSem);

    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "task_com ready (target ws://%s:%d%s, starts on WLAN connect)",
            s_stCfg.server_host, s_stCfg.server_port, s_stCfg.server_path);
    return true;
}
