// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "network_config.h"
#include "system.h"
#include "datapoints.h"
#include "event_manager.h"
#include "debug.h"

#include <string.h>
#include "cJSON.h"
#include "nvs.h"
#include "esp_timer.h"

#define TAG "net_cfg"

/* Trial state machine, persisted in an OWN NVS namespace so it survives
 * datapoint schema bumps AND power losses inside the trial window:
 *   (absent)/0  no trial
 *   1           trial requested (set by Network_Save=4, then reboot)
 *   2           trial window armed on a boot — if we EVER boot again and
 *               still see 2, the window was never confirmed (power loss /
 *               crash with the new credentials) -> immediate rollback
 *   3           rollback performed — marker for the FOLLOWING boot to
 *               surface Network_Trial_State=3, then erased               */
#define TRIAL_NVS_NAMESPACE "netcfg"
#define TRIAL_NVS_KEY       "trial"

static bool     s_bTrialActive;        /* window running in THIS boot      */
static uint32_t s_ulTrialDeadlineS;    /* uptime deadline for confirmation */

/* up_s — device uptime in whole seconds (esp_timer based).
 *
 * Called by: network_config_trial_boot_check, network_config_trial_tick
 */
static uint32_t up_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000ULL); }

/* trial_nvs_get — read the persisted trial marker (0 when absent/unreadable).
 *
 * Own NVS namespace "netcfg", key "trial" (values see table above).
 * Called by: network_config_trial_boot_check
 * Calls: nvs_open/nvs_get_u8
 * Related: trial_nvs_set
 */
static uint8_t trial_nvs_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(TRIAL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    nvs_get_u8(h, TRIAL_NVS_KEY, &v);
    nvs_close(h);
    return v;
}

/* trial_nvs_set — persist the trial marker; 0 erases the key.
 *
 * Commits immediately (the marker must survive an abrupt power loss inside the
 * trial window). Errors are ignored silently (no return value).
 * Called by: network_config_save_handle (1), trial_boot_check (2/0), trial_rollback (3),
 *            network_config_trial_confirm (0)
 * Calls: nvs_set_u8/nvs_erase_key/nvs_commit
 */
static void trial_nvs_set(uint8_t v)
{
    nvs_handle_t h;
    if (nvs_open(TRIAL_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (v) nvs_set_u8(h, TRIAL_NVS_KEY, v);
    else   nvs_erase_key(h, TRIAL_NVS_KEY);
    nvs_commit(h);
    nvs_close(h);
}

/* network.json content, generated into src/network_json_gen.c at build time
 * by tools/ensure_network_json.py (real file is git-ignored; a fresh checkout
 * gets a copy of the committed network.json.example). */
extern const char g_network_json[];

/* ----- small helpers --------------------------------------------------- */

/* Copy a bounded string into a DP_STR slot (always NUL-terminated). */
#define DP_STR_SET(nm, src)                                     \
    do {                                                        \
        strncpy(DP_REF(nm), (src), sizeof(DP_REF(nm)) - 1);     \
        DP_REF(nm)[sizeof(DP_REF(nm)) - 1] = '\0';              \
    } while (0)

/* json_str — string member of a cJSON object or NULL (absent / wrong type).
 *
 * Called by: network_config_defaults_apply
 */
static const char *json_str(const cJSON *root, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(it) ? it->valuestring : NULL;
}

/* ----- defaults from the embedded network.json ------------------------- */

/* network_config_defaults_apply — seed Network_* from the embedded network.json.
 *
 * Runs once per boot right after dp_init(); a no-op when Network_SSID is
 * already set (provisioned). Copies SSID/password/server/IP/mask/gateway,
 * Network_DHCP (bool) and Network_Server_Port, then persists via dp_config_save.
 * No dp_lock: boot context, no concurrent writers yet.
 * Called by: main_init (before network_config_trial_boot_check and wlan_com_connect)
 * Calls: cJSON_Parse(g_network_json), dp_config_save
 * Related: tools/ensure_network_json.py (generator), wlan_credentials_resolve in
 *          main (consumes the SSID/password), wlan_com addressing_apply
 */
void network_config_defaults_apply(void)
{
    /* Provisioning marker: an empty SSID means "never provisioned" (first
     * boot, flash erase, or NVS schema change rejected the stored blob). */
    if (DP_REF(Network_SSID)[0] != '\0') return;

    cJSON *pRoot = cJSON_Parse(g_network_json);
    if (!pRoot) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "embedded network.json unparsable — keeping compiled defaults");
        return;
    }

    const char *s;
    if ((s = json_str(pRoot, "Network_SSID")))       DP_STR_SET(Network_SSID, s);
    if ((s = json_str(pRoot, "Network_Password")))   DP_STR_SET(Network_Password, s);
    if ((s = json_str(pRoot, "Network_Server")))     DP_STR_SET(Network_Server, s);
    if ((s = json_str(pRoot, "Network_IP_Address"))) DP_STR_SET(Network_IP_Address, s);
    if ((s = json_str(pRoot, "Network_Subnetmask"))) DP_STR_SET(Network_Subnetmask, s);
    if ((s = json_str(pRoot, "Network_Gateway")))    DP_STR_SET(Network_Gateway, s);

    const cJSON *it = cJSON_GetObjectItemCaseSensitive(pRoot, "Network_DHCP");
    if (cJSON_IsBool(it)) DP_REF(Network_DHCP) = cJSON_IsTrue(it) ? 1 : 0;
    it = cJSON_GetObjectItemCaseSensitive(pRoot, "Network_Server_Port");
    if (cJSON_IsNumber(it)) DP_REF(Network_Server_Port) = (uint16_t)it->valuedouble;

    cJSON_Delete(pRoot);

    if (dp_config_save() == ESP_OK)
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "defaults applied from network.json (ssid=%s, server=%s, dhcp=%d)",
                DP_REF(Network_SSID), DP_REF(Network_Server), (int)DP_REF(Network_DHCP));
    else
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "defaults applied from network.json (NVS save failed — RAM only)");
}

/* ----- known-good backup ------------------------------------------------ */

/* network_config_backup — copy Network_* into Backup_* (known-good set).
 *
 * Runs in the event-manager dispatch task (main glue_session_backup on
 * EVT_SESSION_READY). The compare runs lock-free, the copy under dp_lock; the
 * NVS write is skipped when nothing changed (flash wear). Only a negotiated
 * server session qualifies a configuration as known-good.
 * Called by: main glue_session_backup (after network_config_trial_confirm)
 * Calls: dp_lock/dp_unlock, dp_config_save
 * Related: restore_from_backup (inverse), Network_Save=3/4 need a backup
 */
void network_config_backup(void)
{
    /* Skip the NVS write if the backup already matches (flash wear). */
    if (DP_REF(Backup_DHCP) == DP_REF(Network_DHCP) &&
        DP_REF(Backup_Server_Port) == DP_REF(Network_Server_Port) &&
        strcmp(DP_REF(Backup_IP_Address), DP_REF(Network_IP_Address)) == 0 &&
        strcmp(DP_REF(Backup_Subnetmask), DP_REF(Network_Subnetmask)) == 0 &&
        strcmp(DP_REF(Backup_Gateway),    DP_REF(Network_Gateway))    == 0 &&
        strcmp(DP_REF(Backup_Server),     DP_REF(Network_Server))     == 0 &&
        strcmp(DP_REF(Backup_SSID),       DP_REF(Network_SSID))       == 0 &&
        strcmp(DP_REF(Backup_Password),   DP_REF(Network_Password))   == 0) {
        logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "backup unchanged");
        return;
    }

    dp_lock(portMAX_DELAY);
    DP_REF(Backup_DHCP)        = DP_REF(Network_DHCP);
    DP_REF(Backup_Server_Port) = DP_REF(Network_Server_Port);
    DP_STR_SET(Backup_IP_Address, DP_REF(Network_IP_Address));
    DP_STR_SET(Backup_Subnetmask, DP_REF(Network_Subnetmask));
    DP_STR_SET(Backup_Gateway,    DP_REF(Network_Gateway));
    DP_STR_SET(Backup_Server,     DP_REF(Network_Server));
    DP_STR_SET(Backup_SSID,       DP_REF(Network_SSID));
    DP_STR_SET(Backup_Password,   DP_REF(Network_Password));
    dp_unlock();

    if (dp_config_save() == ESP_OK)
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "network config backed up (known-good after WLAN + server ok)");
    else
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "backup NVS save failed");
}

/* ----- Network_Save actions --------------------------------------------- */

/* restore_from_backup — copy Backup_* back into Network_* (RAM only).
 *
 * Caller persists (dp_config_save) and reboots as needed; WLAN keeps running
 * on the old credentials until then.
 * Called by: network_config_save_handle (Network_Save=3), trial_rollback
 * Calls: dp_lock/dp_unlock
 * Related: network_config_backup (inverse)
 */
static void restore_from_backup(void)
{
    dp_lock(portMAX_DELAY);
    DP_REF(Network_DHCP)        = DP_REF(Backup_DHCP);
    DP_REF(Network_Server_Port) = DP_REF(Backup_Server_Port);
    DP_STR_SET(Network_IP_Address, DP_REF(Backup_IP_Address));
    DP_STR_SET(Network_Subnetmask, DP_REF(Backup_Subnetmask));
    DP_STR_SET(Network_Gateway,    DP_REF(Backup_Gateway));
    DP_STR_SET(Network_Server,     DP_REF(Backup_Server));
    DP_STR_SET(Network_SSID,       DP_REF(Backup_SSID));
    DP_STR_SET(Network_Password,   DP_REF(Backup_Password));
    dp_unlock();
}

/* network_config_save_handle — execute a Network_Save command value.
 *
 * Context: the caller's task — the WS client task (cloud dp_write, under
 * fp_task's session mutex), the local_server worker task (local dp_write) or
 * the CANopen task (SDO write); all via task_com_apply_dp_write, which strips
 * Network_Save from the batch and calls this AFTER the other points were
 * applied. Actions: 1 persist, 2 persist + deferred reboot (800 ms so the
 * dp_write_result is sent first), 3 restore Backup_* + persist, 4 trial reboot
 * (refused without a known-good backup). Returns false -> dp_write_result
 * "rejected"/"invalid_network_save".
 * Called by: task_com_apply_dp_write
 * Calls: dp_config_save, system_reboot_deferred, trial_nvs_set, restore_from_backup,
 *        event_manager_publish (EVT_NETWORK_CONFIG_SAVED/RESTORED)
 * Related: NETWORK_SAVE_* defines, main glue_pre_reboot (runs before esp_restart)
 */
bool network_config_save_handle(uint8_t ucAction)
{
    switch (ucAction) {
    case NETWORK_SAVE_PERSIST:
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "Network_Save=1: persist");
        dp_config_save();
        event_manager_publish(EVT_NETWORK_CONFIG_SAVED, &ucAction, sizeof(ucAction));
        return true;

    case NETWORK_SAVE_PERSIST_REBOOT:
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "Network_Save=2: persist + reboot");
        dp_config_save();
        event_manager_publish(EVT_NETWORK_CONFIG_SAVED, &ucAction, sizeof(ucAction));
        /* Deferred via core/system (dp_write_result goes out first, then the
         * main-injected pre-reboot hook + esp_restart). */
        return system_reboot_deferred(800);

    case NETWORK_SAVE_RESTORE_BACKUP:
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "Network_Save=3: restore backup");
        restore_from_backup();
        dp_config_save();
        event_manager_publish(EVT_NETWORK_CONFIG_RESTORED, NULL, 0);
        return true;

    case NETWORK_SAVE_TRIAL_REBOOT:
        /* Commit/confirm: without a known-good backup a failed trial could
         * not roll back to anything -> refuse (dp_write_result: rejected). */
        if (DP_REF(Backup_SSID)[0] == '\0') {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "Network_Save=4: REFUSED — no known-good backup yet");
            return false;
        }
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "Network_Save=4: trial reboot (ssid='%s'; rollback to '%s' "
                "unless a session comes up within %u s)",
                DP_REF(Network_SSID), DP_REF(Backup_SSID),
                (unsigned)NETWORK_TRIAL_TIMEOUT_S);
        dp_config_save();                 /* new values ride into the boot  */
        trial_nvs_set(1);                 /* arm: next boot runs the trial  */
        event_manager_publish(EVT_NETWORK_CONFIG_SAVED, &ucAction, sizeof(ucAction));
        return system_reboot_deferred(800);

    default:
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "Network_Save=%u: unknown action", (unsigned)ucAction);
        return false;
    }
}

/* ----- trial lifecycle (Network_Save=4) ---------------------------------- */

/* trial_rollback — abandon the trial config: restore + persist Backup_*, mark 3.
 *
 * Does NOT reboot by itself: trial_tick reboots afterwards (WLAN still runs on
 * the trial credentials), trial_boot_check case 2 simply continues the boot
 * with the restored values.
 * Called by: network_config_trial_boot_check (case 2), network_config_trial_tick
 * Calls: restore_from_backup, dp_config_save, trial_nvs_set(3), event_manager_publish
 * Related: Network_Trial_State datapoint (3 = rolled back)
 */
static void trial_rollback(const char *pstrWhy)
{
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "TRIAL FAILED (%s) — restoring known-good config (ssid='%s')",
            pstrWhy, DP_REF(Backup_SSID));
    restore_from_backup();
    dp_config_save();
    trial_nvs_set(3);                     /* marker: surface state=3 next boot */
    event_manager_publish(EVT_NETWORK_CONFIG_RESTORED, NULL, 0);
}

/* network_config_trial_boot_check — evaluate the trial marker at boot.
 *
 * Marker 1 (set by Network_Save=4 before the reboot): this is the trial boot —
 * advance to 2, arm the 120-s confirmation window, Network_Trial_State=1.
 * Marker 2 on a boot: the previous trial never got confirmed (power loss/crash
 * inside the window) -> roll back immediately, Network_Trial_State=3, clear.
 * Marker 3: previous boot rolled back -> surface state 3, clear.
 * Must run after network_config_defaults_apply and BEFORE wlan_com_connect so
 * a rollback already shapes the credentials of this boot.
 * Called by: main_init
 * Calls: trial_nvs_get/set, trial_rollback, up_s
 * Related: s_bTrialActive/s_ulTrialDeadlineS (consumed by trial_tick/confirm)
 */
void network_config_trial_boot_check(void)
{
    switch (trial_nvs_get()) {
    case 1:                               /* this IS the trial boot */
        trial_nvs_set(2);                 /* power-loss guard: an unconfirmed
                                             2 on a later boot = rollback   */
        s_bTrialActive = true;
        s_ulTrialDeadlineS = up_s() + NETWORK_TRIAL_TIMEOUT_S;
        DP_REF(Network_Trial_State) = 1;
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "TRIAL boot: testing ssid='%s' (%u s to confirm via server "
                "session, else rollback to '%s')", DP_REF(Network_SSID),
                (unsigned)NETWORK_TRIAL_TIMEOUT_S, DP_REF(Backup_SSID));
        break;
    case 2:                               /* trial never confirmed: power was
                                             lost inside the window */
        trial_rollback("power loss during trial window");
        DP_REF(Network_Trial_State) = 3;
        trial_nvs_set(0);                 /* rollback done + state surfaced */
        break;                            /* boot continues with OLD config */
    case 3:                               /* previous boot rolled back */
        DP_REF(Network_Trial_State) = 3;
        trial_nvs_set(0);
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "running on ROLLED-BACK config (last trial failed)");
        break;
    default:
        break;
    }
}

/* network_config_trial_tick — 5-s poll of the trial deadline.
 *
 * Runs in the main_monitor task. Once the window expires without a confirmed
 * session: rollback + deferred reboot (1 s). Idempotent after the first fire.
 * Called by: main_monitor_cycle
 * Calls: trial_rollback, system_reboot_deferred
 * Related: network_config_trial_confirm (disarms before the deadline)
 */
void network_config_trial_tick(void)
{
    if (!s_bTrialActive || up_s() < s_ulTrialDeadlineS) return;
    s_bTrialActive = false;
    trial_rollback("no server session within the window");
    /* Reboot to apply the restored credentials (WLAN runs on the trial
     * ones right now); the next boot surfaces Network_Trial_State=3. */
    system_reboot_deferred(1000);
}

/* network_config_trial_confirm — a negotiated server session confirms the trial.
 *
 * Runs in the event-manager dispatch task (EVT_SESSION_READY). Clears the NVS
 * marker and sets Network_Trial_State=2; the subsequent network_config_backup
 * (same glue function) turns the confirmed values into the new known-good set.
 * No-op when no trial window is active.
 * Called by: main glue_session_backup
 * Calls: trial_nvs_set(0)
 * Related: network_config_trial_tick (the failing counterpart)
 */
void network_config_trial_confirm(void)
{
    if (!s_bTrialActive) return;
    s_bTrialActive = false;
    trial_nvs_set(0);
    DP_REF(Network_Trial_State) = 2;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "TRIAL CONFIRMED: server session up — new WLAN config is now "
            "permanent (backup follows on this session)");
}
