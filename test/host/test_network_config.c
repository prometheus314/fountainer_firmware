// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/network_config.c against the real datapoints
 * (datapoints.c + cJSON) and mocks for NVS/time/events/reboot:
 *   - defaults_apply from the embedded network.json (only with an empty SSID)
 *   - backup/restore of the Network_* <-> Backup_* points, flash-wear skip
 *   - Network_Save 1..4 (persist, persist+reboot, restore, trial) + unknown
 *   - trial state machine across "reboots": arm -> boot -> confirm/timeout/
 *     power-loss -> rollback marker, NVS u8 marker as on the target.
 */
#include <string.h>
#include "tcheck.h"
#include "datapoints.h"
#include "network_config.h"
#include "stubs_common.h"
#include "nvs.h"

/* Embedded defaults (otherwise from src/network/network_json_gen.c). */
const char g_network_json[] =
    "{\"Network_SSID\":\"TestNet\",\"Network_Password\":\"secret123\","
    "\"Network_Server\":\"192.168.1.82\",\"Network_Server_Port\":4443,"
    "\"Network_DHCP\":false,\"Network_IP_Address\":\"192.168.1.101\","
    "\"Network_Subnetmask\":\"255.255.255.0\",\"Network_Gateway\":\"192.168.1.1\"}";

static void set_str(char *dst, size_t n, const char *s) { strncpy(dst, s, n - 1); dst[n - 1] = 0; }
#define SET(nm, s) set_str(DP_REF(nm), sizeof(DP_REF(nm)), (s))

static void test_defaults(void)
{
    DP_REF(Network_SSID)[0] = 0;
    network_config_defaults_apply();
    TCHECK(!strcmp(DP_REF(Network_SSID), "TestNet"), "defaults: SSID from network.json");
    TCHECK(!strcmp(DP_REF(Network_Password), "secret123"), "defaults: password");
    TCHECK(!strcmp(DP_REF(Network_Server), "192.168.1.82") && DP_REF(Network_Server_Port) == 4443, "defaults: server/port");
    TCHECK(DP_REF(Network_DHCP) == 0 && !strcmp(DP_REF(Network_IP_Address), "192.168.1.101"), "defaults: DHCP off + static IP");
    TCHECK(!strcmp(DP_REF(Network_Gateway), "192.168.1.1"), "defaults: gateway");
    TCHECK(strstr(g_stub.log_last, "defaults applied") != NULL, "defaults: log");
    TCHECK(strstr(g_stub.log_last, "secret123") == NULL, "defaults: password NOT in the log");

    /* Provisioned (SSID set): the defaults are NOT applied again. */
    SET(Network_SSID, "My-WLAN"); SET(Network_Server, "pi002");
    network_config_defaults_apply();
    TCHECK(!strcmp(DP_REF(Network_SSID), "My-WLAN") && !strcmp(DP_REF(Network_Server), "pi002"),
           "defaults: provisioned values stay");
}

static void test_backup_restore(void)
{
    stub_reset();
    SET(Network_SSID, "My-WLAN"); SET(Network_Password, "pw-1"); SET(Network_Server, "pi002");
    DP_REF(Network_Server_Port) = 8443; DP_REF(Network_DHCP) = 1;
    SET(Network_IP_Address, ""); SET(Network_Subnetmask, ""); SET(Network_Gateway, "");
    DP_REF(Backup_SSID)[0] = 0;

    int blobs = g_mock_nvs_set_blob_count;
    network_config_backup();
    TCHECK(!strcmp(DP_REF(Backup_SSID), "My-WLAN") && !strcmp(DP_REF(Backup_Password), "pw-1"),
           "backup: SSID/password copied");
    TCHECK(DP_REF(Backup_Server_Port) == 8443 && DP_REF(Backup_DHCP) == 1 && !strcmp(DP_REF(Backup_Server), "pi002"),
           "backup: port/DHCP/server copied");
    TCHECK(g_mock_nvs_set_blob_count > blobs, "backup: NVS written");
    TCHECK(strstr(g_stub.log_last, "pw-1") == NULL, "backup: password not in the log");

    blobs = g_mock_nvs_set_blob_count;
    network_config_backup();
    TCHECK(g_mock_nvs_set_blob_count == blobs, "backup unchanged: NO flash write");
    TCHECK(strstr(g_stub.log_last, "backup unchanged") != NULL, "backup unchanged: log");

    /* Restore via Network_Save=3. */
    SET(Network_SSID, "Wrong"); DP_REF(Network_Server_Port) = 1;
    TCHECK(network_config_save_handle(NETWORK_SAVE_RESTORE_BACKUP), "Save=3 accepted");
    TCHECK(!strcmp(DP_REF(Network_SSID), "My-WLAN") && DP_REF(Network_Server_Port) == 8443, "Save=3: Network_* from backup");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_RESTORED, "Save=3: EVT_NETWORK_CONFIG_RESTORED");
    TCHECK(g_stub.reboot_calls == 0, "Save=3: no reboot");
}

static void test_save_actions(void)
{
    stub_reset();
    TCHECK(network_config_save_handle(NETWORK_SAVE_PERSIST), "Save=1 accepted");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_SAVED && g_stub.publish_payload[0] == 1, "Save=1: SAVED event with action 1");
    TCHECK(g_stub.reboot_calls == 0, "Save=1: no reboot");

    TCHECK(network_config_save_handle(NETWORK_SAVE_PERSIST_REBOOT), "Save=2 accepted");
    TCHECK(g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 800, "Save=2: deferred reboot 800 ms");
    TCHECK(g_stub.publish_payload[0] == 2, "Save=2: SAVED event with action 2");

    TCHECK(!network_config_save_handle(7), "Save=7: unknown -> rejected");
    TCHECK(!network_config_save_handle(0), "Save=0: rejected");
}

static void test_trial(void)
{
    /* Without a backup: trial refused (there would be nothing to roll back to). */
    stub_reset();
    DP_REF(Backup_SSID)[0] = 0;
    g_mock_nvs_u8_present = 0;
    TCHECK(!network_config_save_handle(NETWORK_SAVE_TRIAL_REBOOT), "Save=4 without backup: rejected");
    TCHECK(g_stub.reboot_calls == 0 && !g_mock_nvs_u8_present, "Save=4 without backup: no reboot, no marker");

    /* Backup present -> arm. */
    SET(Network_SSID, "Old"); SET(Network_Password, "old-pw"); SET(Network_Server, "pi002");
    network_config_backup();
    SET(Network_SSID, "New"); SET(Network_Password, "new-pw");
    stub_reset();
    TCHECK(network_config_save_handle(NETWORK_SAVE_TRIAL_REBOOT), "Save=4 with backup: accepted");
    TCHECK(g_mock_nvs_u8_present && g_mock_nvs_u8_value == 1, "Save=4: NVS marker 1 (armed)");
    TCHECK(g_stub.reboot_calls == 1 && strstr(g_stub.log_last, "new-pw") == NULL, "Save=4: reboot, password not in the log");

    /* "Reboot" 1: trial boot. */
    g_mock_time_us = 5 * 1000000LL;
    stub_reset();
    network_config_trial_boot_check();
    TCHECK(g_mock_nvs_u8_value == 2 && DP_REF(Network_Trial_State) == 1, "trial boot: marker 2, Trial_State 1");
    TCHECK(!strcmp(DP_REF(Network_SSID), "New"), "trial boot: runs with the new SSID");
    network_config_trial_tick();
    g_mock_time_us += (NETWORK_TRIAL_TIMEOUT_S - 1) * 1000000LL;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == 0 && !strcmp(DP_REF(Network_SSID), "New"), "tick before expiry: nothing happens");

    /* Timeout -> rollback + reboot, marker 3. */
    g_mock_time_us += 2 * 1000000LL;
    network_config_trial_tick();
    TCHECK(!strcmp(DP_REF(Network_SSID), "Old") && !strcmp(DP_REF(Network_Password), "old-pw"), "timeout: backup restored");
    TCHECK(g_mock_nvs_u8_value == 3 && g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 1000, "timeout: marker 3 + reboot(1000)");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_RESTORED, "timeout: RESTORED event");
    int rb = g_stub.reboot_calls;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == rb, "timeout: later tick is idempotent");

    /* "Reboot" 2: marker 3 -> Trial_State 3 visible, marker cleared. */
    DP_REF(Network_Trial_State) = 0;
    network_config_trial_boot_check();
    TCHECK(DP_REF(Network_Trial_State) == 3 && !g_mock_nvs_u8_present, "boot after rollback: Trial_State 3, marker gone");

    /* Normal boot: nothing. */
    DP_REF(Network_Trial_State) = 0;
    network_config_trial_boot_check();
    TCHECK(DP_REF(Network_Trial_State) == 0, "normal boot: Trial_State stays 0");

    /* Confirm path: marker 1 -> boot -> session -> marker gone, state 2. */
    SET(Network_SSID, "New2");
    g_mock_nvs_u8_value = 1; g_mock_nvs_u8_present = 1;
    stub_reset();
    network_config_trial_boot_check();
    network_config_trial_confirm();
    TCHECK(!g_mock_nvs_u8_present && DP_REF(Network_Trial_State) == 2, "confirm: marker cleared, Trial_State 2");
    g_mock_time_us += (NETWORK_TRIAL_TIMEOUT_S + 5) * 1000000LL;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == 0 && !strcmp(DP_REF(Network_SSID), "New2"), "confirm: a later tick does NOT roll back");
    network_config_trial_confirm();
    TCHECK(DP_REF(Network_Trial_State) == 2, "confirm without trial: no-op");

    /* Power loss inside the window: marker 2 at boot -> immediate rollback. */
    SET(Network_SSID, "New3");
    g_mock_nvs_u8_value = 2; g_mock_nvs_u8_present = 1;
    stub_reset();
    network_config_trial_boot_check();
    TCHECK(!strcmp(DP_REF(Network_SSID), "Old") && DP_REF(Network_Trial_State) == 3 && !g_mock_nvs_u8_present,
           "power-loss boot: rollback, Trial_State 3, marker gone");
    TCHECK(g_stub.reboot_calls == 0, "power-loss boot: no further reboot (keeps running with the old config)");
}

int main(void)
{
    stub_reset();
    dp_init(NULL);
    test_defaults();
    test_backup_restore();
    test_save_actions();
    test_trial();
    return tcheck_summary("network_config");
}
