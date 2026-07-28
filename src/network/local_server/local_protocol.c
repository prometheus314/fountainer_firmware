// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_protocol — Fountain v2.2 ueber den lokalen WSS-Transport
 * (firmware_server.md §4/§5, Umsetzungsplan AP5).
 *
 * Der ESP32 bleibt das Fountain-DEVICE: pro akzeptierter Verbindung sendet
 * ER hello; der Wartungs-Client (Fountain-SERVER-Rolle) antwortet hello_ack,
 * verifiziert den signierten ota_check-Proof und schaltet mit ota_none auf
 * RUNNING (§48 Variante A — null Protokollaenderung).
 *
 * CONTROL-PARITAET: on_dp_write/on_command/fill_log_batch/on_log_ack_prev/
 * fill_history_batch sind
 * gesetzt und rufen die GEMEINSAME Cloud-Anwendungslogik (task_com_apply_*) —
 * identischer Funktionsumfang wie die Web-UI. Der Isolationsvertrag bleibt
 * gewahrt: die task_com_apply_*-Varianten rufen KEIN power_mgmt_activity_note()
 * (lokale Sessions halten das Geraet nicht im HIGH-Power-Modus); on_ready/
 * on_session_lost/on_alive/on_ota/fill_changes bleiben NULL — lokale Sessions
 * beruehren weder Cloud-Events (Config-Backup!) noch den WD_SESSION-Watchdog
 * noch die On-Change-Baseline.
 */
#include <stdio.h>

#include "esp_app_desc.h"

#include "datapoints.h"
#include "debug.h"
#include "factory_config.h"
#include "fp_session.h"
#include "local_server.h"
#include "task_com.h"

static const char *TAG = "local_proto";

#define LOCAL_JSON_STRIKES_MAX 3      /* ungueltige Nachrichten -> close (§33) */

/* ----- Callbacks --------------------------------------------------------- */
/* cb_local_fill_snapshot — fp_config_t.fill_snapshot for local sessions.
 *
 * local_worker task. Like task_com cb_fill_snapshot but WITHOUT the power_mgmt
 * activity note and with dp_report_full_noreset, so the cloud's on-change
 * baseline (dp_report_changes deltas) stays untouched.
 * Called by: fp_session dp_report_send_names (dp_read from the maintenance client)
 * Calls: dp_refresh, dp_read_into, dp_report_full_noreset
 */
static void cb_local_fill_snapshot(cJSON *dp_out, const cJSON *names, void *user)
{
    (void)user;
    dp_refresh();
    if (names && cJSON_GetArraySize((cJSON *)names) > 0)
        dp_read_into(names, dp_out, NULL);
    else
        dp_report_full_noreset(dp_out);   /* Cloud-Baseline unangetastet */
}

/* dp_write/command/log_read: gemeinsame Cloud-Logik (kein power_note). Duenne
 * Wrapper wegen des zusaetzlichen user-Parameters der fp_config-Callbacks. */
/* cb_local_on_dp_write — fp_config_t.on_dp_write for local sessions.
 *
 * local_worker task; the frame was MAC-verified by fp_session (same HMAC key
 * as the cloud, per-connection nonces). Shares the cloud logic incl.
 * Network_Save / Log_Command handling and NVS persistence.
 * Called by: fp_session handle_dp_write
 * Calls: task_com_apply_dp_write
 */
static void cb_local_on_dp_write(const cJSON *dp, cJSON *result_out, void *user)
{
    (void)user;
    task_com_apply_dp_write(dp, result_out);
}

/* cb_local_on_command — fp_config_t.on_command for local sessions.
 *
 * local_worker task. Same vocabulary as the cloud (set_state, turn_on_duration,
 * restart, reboot, wd_fault, link_fault) via the shared task_com logic.
 * Called by: fp_session handle_command
 * Calls: task_com_apply_command
 */
static void cb_local_on_command(const cJSON *cmd_msg, cJSON *result_out, void *user)
{
    (void)user;
    task_com_apply_command(cmd_msg, result_out);
}

/* ----- lokale fp_config_t (eine Instanz fuer beide Slots) ---------------- */
static fp_config_t s_stLocalCfg;          /* langlebig — Sessions referenzieren */
/* s_acSerialHex: serial as %016llX (fp_config.serial). */
static char        s_acSerialHex[17];

/* local_cfg_get — lazily build the shared fp_config_t for all local sessions.
 *
 * First call (worker task, first DESC_OPEN) fills identity (device_id, serial,
 * HMAC kid/key from factory_config — identical to the cloud config built in
 * task_com_start), fw/hw version, no bearer, no periodic intervals, and the
 * callback set documented in the file header; later calls return the cached
 * instance. Transport fields (server host/TLS) stay unset — the local server
 * owns the transport.
 * Called by: local_protocol_on_open
 * Calls: factory_config_get, esp_app_get_description
 * Related: task_com_start (cloud sibling), fp_config_t (fountain_proto.h)
 */
static const fp_config_t *local_cfg_get(void)
{
    if (!s_stLocalCfg.device_id) {
        const factory_config_t *fc = factory_config_get();
        snprintf(s_acSerialHex, sizeof s_acSerialHex, "%016llX",
                 (unsigned long long)fc->serial);
        s_stLocalCfg.device_id     = fc->device_id;
        s_stLocalCfg.serial        = s_acSerialHex;
        s_stLocalCfg.bearer_token  = "";            /* lokal kein Bearer (Plan) */
        s_stLocalCfg.auth_kid      = fc->hmac_kid;
        s_stLocalCfg.auth_key      = fc->hmac_key;
        s_stLocalCfg.auth_key_len  = sizeof fc->hmac_key;
        s_stLocalCfg.fw_version    = esp_app_get_description()->version;
        s_stLocalCfg.hw_rev        = fc->hw_rev;
        s_stLocalCfg.heartbeat_s   = 0;             /* kein periodischer Tick  */
        s_stLocalCfg.report_s      = 0;
        s_stLocalCfg.fill_snapshot = cb_local_fill_snapshot;
        /* CONTROL-Paritaet: Schreiben/Kommandos/Log-Pull wie die Cloud. */
        s_stLocalCfg.on_dp_write     = cb_local_on_dp_write;
        s_stLocalCfg.on_command      = cb_local_on_command;
        s_stLocalCfg.fill_log_batch  = task_com_fill_log_batch;
        s_stLocalCfg.on_log_ack_prev = task_com_log_ack_prev;
        s_stLocalCfg.fill_history_batch = task_com_fill_history_batch;
        /* Bewusst NULL: on_ready/on_session_lost/on_alive/on_ota/fill_changes
         * (Kopfkommentar — Cloud-Isolation). */
    }
    return &s_stLocalCfg;
}

/* ----- Transport-Adapter -------------------------------------------------- */
/* local_send_adapter — fp_transport_send_t: route a frame to this session's socket.
 *
 * ctx is the local_session_t registered in local_protocol_on_open. The JSON is
 * copied by local_server_send (fp_session frees its buffer right after).
 * Called by: fp_session send_msg
 * Calls: local_server_session_send
 */
static bool local_send_adapter(void *ctx, const char *json)
{
    return local_server_session_send((local_session_t *)ctx, json);
}

/* ----- Hooks aus local_server.c (ueberschreiben die weak-Defaults) -------- */
/* local_protocol_on_open — new connection: init the Fountain session, send hello.
 *
 * local_worker task (DESC_OPEN). Binds fp_session to the shared config and
 * this session as transport context, clears the JSON strike counter and sends
 * hello (device role). A failed send force-closes the connection.
 * Called by: local_server worker_task
 * Calls: fp_session_init, fp_session_reset, fp_session_hello_send,
 *        local_server_session_close
 * Related: local_protocol_on_close (counterpart)
 */
void local_protocol_on_open(local_session_t *s)
{
    fp_session_init(&s->protocol, local_cfg_get(), local_send_adapter, s);
    fp_session_reset(&s->protocol);
    s->json_strikes = 0;
    if (!fp_session_hello_send(&s->protocol))
        local_server_session_close(s);
}

/* local_protocol_on_frame — feed one received text frame into fp_session.
 *
 * local_worker task (DESC_FRAME). Invalid JSON counts a strike; the third
 * strike (LOCAL_JSON_STRIKES_MAX, never reset during a connection) closes the
 * session. Promotes the slot to LOCAL_SESSION_RUNNING once fp_session reports
 * running (client sent ota_none after the verified ota_check proof).
 * Called by: local_server worker_task
 * Calls: fp_session_message_handle, fp_session_running, local_server_session_close
 */
void local_protocol_on_frame(local_session_t *s, const char *json)
{
    if (!fp_session_message_handle(&s->protocol, json)) {
        if (++s->json_strikes >= LOCAL_JSON_STRIKES_MAX) {
            local_server_session_close(s);
            return;
        }
    }
    if (fp_session_running(&s->protocol) && s->state == LOCAL_SESSION_CONNECTED) {
        s->state = LOCAL_SESSION_RUNNING;
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "local session running (conn %u)", (unsigned)s->connection_id);
    }
}

/* local_protocol_on_close — diagnostics hook before the slot is released.
 *
 * Only logs; the zeroisation (fp_session_close) is done by session_cleanup.
 * Called by: local_server session_cleanup
 */
void local_protocol_on_close(local_session_t *s)
{
    /* fp_session_close() (Zeroization) macht local_server.c im Cleanup. */
    logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG,
            "local session closed (conn %u, running=%d)",
            (unsigned)s->connection_id, (int)fp_session_running(&s->protocol));
}
