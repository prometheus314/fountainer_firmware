// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test von src/network/network_config.c gegen die echten Datenpunkte
 * (datapoints.c + cJSON) und Mocks fuer NVS/Zeit/Events/Reboot:
 *   - defaults_apply aus eingebettetem network.json (nur bei leerer SSID)
 *   - backup/restore der Network_* <-> Backup_* Punkte, Flash-Schonung
 *   - Network_Save 1..4 (persist, persist+reboot, restore, trial) + unknown
 *   - Trial-Zustandsautomat ueber "Reboots": arm -> boot -> confirm/timeout/
 *     power-loss -> rollback-Marker, NVS-u8-Marker wie auf dem Target.
 */
#include <string.h>
#include "tcheck.h"
#include "datapoints.h"
#include "network_config.h"
#include "stubs_common.h"
#include "nvs.h"

/* Eingebettete Defaults (sonst aus src/network/network_json_gen.c). */
const char g_network_json[] =
    "{\"Network_SSID\":\"TestNet\",\"Network_Password\":\"geheim123\","
    "\"Network_Server\":\"192.168.1.82\",\"Network_Server_Port\":4443,"
    "\"Network_DHCP\":false,\"Network_IP_Address\":\"192.168.1.101\","
    "\"Network_Subnetmask\":\"255.255.255.0\",\"Network_Gateway\":\"192.168.1.1\"}";

static void set_str(char *dst, size_t n, const char *s) { strncpy(dst, s, n - 1); dst[n - 1] = 0; }
#define SET(nm, s) set_str(DP_REF(nm), sizeof(DP_REF(nm)), (s))

static void test_defaults(void)
{
    DP_REF(Network_SSID)[0] = 0;
    network_config_defaults_apply();
    TCHECK(!strcmp(DP_REF(Network_SSID), "TestNet"), "defaults: SSID aus network.json");
    TCHECK(!strcmp(DP_REF(Network_Password), "geheim123"), "defaults: Passwort");
    TCHECK(!strcmp(DP_REF(Network_Server), "192.168.1.82") && DP_REF(Network_Server_Port) == 4443, "defaults: Server/Port");
    TCHECK(DP_REF(Network_DHCP) == 0 && !strcmp(DP_REF(Network_IP_Address), "192.168.1.101"), "defaults: DHCP aus + statische IP");
    TCHECK(!strcmp(DP_REF(Network_Gateway), "192.168.1.1"), "defaults: Gateway");
    TCHECK(strstr(g_stub.log_last, "defaults applied") != NULL, "defaults: Log");
    TCHECK(strstr(g_stub.log_last, "geheim123") == NULL, "defaults: Passwort NICHT im Log");

    /* Provisioniert (SSID gesetzt): Defaults werden NICHT erneut angewendet. */
    SET(Network_SSID, "Mein-WLAN"); SET(Network_Server, "pi002");
    network_config_defaults_apply();
    TCHECK(!strcmp(DP_REF(Network_SSID), "Mein-WLAN") && !strcmp(DP_REF(Network_Server), "pi002"),
           "defaults: provisionierte Werte bleiben");
}

static void test_backup_restore(void)
{
    stub_reset();
    SET(Network_SSID, "Mein-WLAN"); SET(Network_Password, "pw-1"); SET(Network_Server, "pi002");
    DP_REF(Network_Server_Port) = 8443; DP_REF(Network_DHCP) = 1;
    SET(Network_IP_Address, ""); SET(Network_Subnetmask, ""); SET(Network_Gateway, "");
    DP_REF(Backup_SSID)[0] = 0;

    int blobs = g_mock_nvs_set_blob_count;
    network_config_backup();
    TCHECK(!strcmp(DP_REF(Backup_SSID), "Mein-WLAN") && !strcmp(DP_REF(Backup_Password), "pw-1"),
           "backup: SSID/Passwort kopiert");
    TCHECK(DP_REF(Backup_Server_Port) == 8443 && DP_REF(Backup_DHCP) == 1 && !strcmp(DP_REF(Backup_Server), "pi002"),
           "backup: Port/DHCP/Server kopiert");
    TCHECK(g_mock_nvs_set_blob_count > blobs, "backup: NVS geschrieben");
    TCHECK(strstr(g_stub.log_last, "pw-1") == NULL, "backup: Passwort nicht im Log");

    blobs = g_mock_nvs_set_blob_count;
    network_config_backup();
    TCHECK(g_mock_nvs_set_blob_count == blobs, "backup unveraendert: KEIN Flash-Schreiben");
    TCHECK(strstr(g_stub.log_last, "backup unchanged") != NULL, "backup unveraendert: Log");

    /* Restore ueber Network_Save=3. */
    SET(Network_SSID, "Falsch"); DP_REF(Network_Server_Port) = 1;
    TCHECK(network_config_save_handle(NETWORK_SAVE_RESTORE_BACKUP), "Save=3 akzeptiert");
    TCHECK(!strcmp(DP_REF(Network_SSID), "Mein-WLAN") && DP_REF(Network_Server_Port) == 8443, "Save=3: Network_* aus Backup");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_RESTORED, "Save=3: EVT_NETWORK_CONFIG_RESTORED");
    TCHECK(g_stub.reboot_calls == 0, "Save=3: kein Reboot");
}

static void test_save_actions(void)
{
    stub_reset();
    TCHECK(network_config_save_handle(NETWORK_SAVE_PERSIST), "Save=1 akzeptiert");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_SAVED && g_stub.publish_payload[0] == 1, "Save=1: SAVED-Event mit Aktion 1");
    TCHECK(g_stub.reboot_calls == 0, "Save=1: kein Reboot");

    TCHECK(network_config_save_handle(NETWORK_SAVE_PERSIST_REBOOT), "Save=2 akzeptiert");
    TCHECK(g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 800, "Save=2: verzoegerter Reboot 800 ms");
    TCHECK(g_stub.publish_payload[0] == 2, "Save=2: SAVED-Event mit Aktion 2");

    TCHECK(!network_config_save_handle(7), "Save=7: unbekannt -> abgelehnt");
    TCHECK(!network_config_save_handle(0), "Save=0: abgelehnt");
}

static void test_trial(void)
{
    /* Ohne Backup: Trial verweigert (es gaebe nichts zum Zurueckrollen). */
    stub_reset();
    DP_REF(Backup_SSID)[0] = 0;
    g_mock_nvs_u8_present = 0;
    TCHECK(!network_config_save_handle(NETWORK_SAVE_TRIAL_REBOOT), "Save=4 ohne Backup: abgelehnt");
    TCHECK(g_stub.reboot_calls == 0 && !g_mock_nvs_u8_present, "Save=4 ohne Backup: kein Reboot, kein Marker");

    /* Backup vorhanden -> armieren. */
    SET(Network_SSID, "Alt"); SET(Network_Password, "alt-pw"); SET(Network_Server, "pi002");
    network_config_backup();
    SET(Network_SSID, "Neu"); SET(Network_Password, "neu-pw");
    stub_reset();
    TCHECK(network_config_save_handle(NETWORK_SAVE_TRIAL_REBOOT), "Save=4 mit Backup: akzeptiert");
    TCHECK(g_mock_nvs_u8_present && g_mock_nvs_u8_value == 1, "Save=4: NVS-Marker 1 (armiert)");
    TCHECK(g_stub.reboot_calls == 1 && strstr(g_stub.log_last, "neu-pw") == NULL, "Save=4: Reboot, Passwort nicht im Log");

    /* "Reboot" 1: Trial-Boot. */
    g_mock_time_us = 5 * 1000000LL;
    stub_reset();
    network_config_trial_boot_check();
    TCHECK(g_mock_nvs_u8_value == 2 && DP_REF(Network_Trial_State) == 1, "Trial-Boot: Marker 2, Trial_State 1");
    TCHECK(!strcmp(DP_REF(Network_SSID), "Neu"), "Trial-Boot: laeuft mit neuer SSID");
    network_config_trial_tick();
    g_mock_time_us += (NETWORK_TRIAL_TIMEOUT_S - 1) * 1000000LL;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == 0 && !strcmp(DP_REF(Network_SSID), "Neu"), "Tick vor Ablauf: nichts passiert");

    /* Timeout -> Rollback + Reboot, Marker 3. */
    g_mock_time_us += 2 * 1000000LL;
    network_config_trial_tick();
    TCHECK(!strcmp(DP_REF(Network_SSID), "Alt") && !strcmp(DP_REF(Network_Password), "alt-pw"), "Timeout: Backup zurueckgespielt");
    TCHECK(g_mock_nvs_u8_value == 3 && g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 1000, "Timeout: Marker 3 + Reboot(1000)");
    TCHECK(g_stub.publish_last == EVT_NETWORK_CONFIG_RESTORED, "Timeout: RESTORED-Event");
    int rb = g_stub.reboot_calls;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == rb, "Timeout: Tick danach idempotent");

    /* "Reboot" 2: Marker 3 -> Trial_State 3 sichtbar, Marker geloescht. */
    DP_REF(Network_Trial_State) = 0;
    network_config_trial_boot_check();
    TCHECK(DP_REF(Network_Trial_State) == 3 && !g_mock_nvs_u8_present, "Boot nach Rollback: Trial_State 3, Marker weg");

    /* Normaler Boot: nichts. */
    DP_REF(Network_Trial_State) = 0;
    network_config_trial_boot_check();
    TCHECK(DP_REF(Network_Trial_State) == 0, "Normaler Boot: Trial_State bleibt 0");

    /* Bestaetigungspfad: Marker 1 -> Boot -> Session -> Marker weg, State 2. */
    SET(Network_SSID, "Neu2");
    g_mock_nvs_u8_value = 1; g_mock_nvs_u8_present = 1;
    stub_reset();
    network_config_trial_boot_check();
    network_config_trial_confirm();
    TCHECK(!g_mock_nvs_u8_present && DP_REF(Network_Trial_State) == 2, "Confirm: Marker geloescht, Trial_State 2");
    g_mock_time_us += (NETWORK_TRIAL_TIMEOUT_S + 5) * 1000000LL;
    network_config_trial_tick();
    TCHECK(g_stub.reboot_calls == 0 && !strcmp(DP_REF(Network_SSID), "Neu2"), "Confirm: spaeterer Tick rollt NICHT zurueck");
    network_config_trial_confirm();
    TCHECK(DP_REF(Network_Trial_State) == 2, "Confirm ohne Trial: no-op");

    /* Stromausfall im Fenster: Marker 2 beim Boot -> sofortiger Rollback. */
    SET(Network_SSID, "Neu3");
    g_mock_nvs_u8_value = 2; g_mock_nvs_u8_present = 1;
    stub_reset();
    network_config_trial_boot_check();
    TCHECK(!strcmp(DP_REF(Network_SSID), "Alt") && DP_REF(Network_Trial_State) == 3 && !g_mock_nvs_u8_present,
           "Power-Loss-Boot: Rollback, Trial_State 3, Marker weg");
    TCHECK(g_stub.reboot_calls == 0, "Power-Loss-Boot: kein weiterer Reboot (laeuft mit alter Config weiter)");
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
