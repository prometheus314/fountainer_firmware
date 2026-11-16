// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/wlan_com.c — event-driven WLAN station handling:
 *   - API gates before init, one-time init (handlers, country table)
 *   - wlan_com_connect: credential copy into the driver arrays (incl. the
 *     maximum lengths 32 / 64), DHCP vs. static addressing, power save
 *   - event handler: state observer, reconnect backoff 5 s .. 120 s and its
 *     reset, disconnect counter, EVT_WLAN_* events, datapoint mirror on GOT_IP
 *   - reboot teardown: no reconnect, no counting
 *   - legacy credential migration (unterminated driver arrays)
 * The Wi-Fi driver, esp_netif, the event loop and the timer are mocks; the real
 * net_utils.c and datapoint store are linked.
 */
#include <arpa/inet.h>
#include <string.h>

#include "tcheck.h"
#include "datapoints.h"
#include "mock_net.h"
#include "stubs_common.h"
#include "wlan_com.h"

static int          s_slCbCalls;
static wlan_state_t s_eCbState;
static void        *s_pvCbCtx;
static void state_cb(wlan_state_t e, void *ctx) { s_slCbCalls++; s_eCbState = e; s_pvCbCtx = ctx; }

static void disconnect_ev(uint8_t reason)
{
    wifi_event_sta_disconnected_t st = { .reason = reason };
    mock_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &st);
}
static void got_ip_ev(const char *ip, const char *mask, const char *gw)
{
    ip_event_got_ip_t st = {0};
    st.ip_info.ip.addr = inet_addr(ip);
    st.ip_info.netmask.addr = inet_addr(mask);
    st.ip_info.gw.addr = inet_addr(gw);
    mock_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &st);
}
static unsigned backoff_ms(void) { return (unsigned)(g_mn.timer_timeout_us / 1000); }

static void test_before_init(void)
{
    char acS[64] = "x", acP[65] = "y";
    TCHECK(!wlan_com_connected_get() && wlan_com_disconnect_count_get() == 0, "before init: not connected, no drops");
    TCHECK(!wlan_com_saved_credentials_get(acS, sizeof acS, acP, sizeof acP), "before init: no saved credentials");
    wlan_com_ps_low_set(true);
    TCHECK(g_mn.wifi_ps_calls == 0, "before init: power-save request ignored");
    wlan_com_teardown_for_reboot(1000);
    TCHECK(g_mn.wifi_disconnect_calls == 0 && g_mn.evgroup_wait_calls == 0,
           "before init: teardown sends no deauth and does not wait");
}

static void test_init(void)
{
    TCHECK(wlan_com_init(), "init ok");
    TCHECK(g_mn.handler_n == 2, "two event registrations (WIFI_EVENT any, IP_EVENT got-ip)");
    TCHECK(!strcmp(g_mn.wifi_country.cc, "DE") && g_mn.wifi_country.schan == 1 && g_mn.wifi_country.nchan == 13 &&
           g_mn.wifi_country.policy == WIFI_COUNTRY_POLICY_MANUAL, "country table forced to DE, channels 1-13");
    TCHECK(wlan_com_init() && g_mn.handler_n == 2 && g_mn.wifi_country_calls == 1, "second init is a no-op");
    TCHECK(g_mn.wifi_start_calls == 0 && g_mn.wifi_connect_calls == 0, "init does not connect");
}

static void test_connect(void)
{
    TCHECK(!wlan_com_connect(NULL, "pw") && !wlan_com_connect("ssid", NULL), "NULL ssid / password: false");
    TCHECK(!wlan_com_connect("", "pw") && g_mn.wifi_set_config_calls == 0, "empty SSID: WLAN stays inactive");

    DP_REF(Network_DHCP) = true;
    TCHECK(wlan_com_connect("lab-net", "secret-psk"), "connect ok");
    const wifi_sta_config_t *c = &g_mn.wifi_cfg_set.sta;
    TCHECK(!strcmp((const char *)c->ssid, "lab-net") && !strcmp((const char *)c->password, "secret-psk"),
           "credentials programmed");
    TCHECK(c->threshold.authmode == WIFI_AUTH_WPA2_PSK && !c->pmf_cfg.capable && !c->pmf_cfg.required &&
           c->scan_method == WIFI_ALL_CHANNEL_SCAN, "WPA2-PSK, no PMF, all-channel scan");
    TCHECK(g_mn.wifi_start_calls == 1 && g_mn.wifi_ps_calls == 1 && g_mn.wifi_ps_last == WIFI_PS_NONE,
           "driver started, power save off");
    TCHECK(g_mn.dhcpc_start_calls == 1 && g_mn.set_ip_calls == 0, "Network_DHCP: DHCP client");

    /* Maximum lengths: 32-character SSID and 64-character PSK (hex form) fill the
     * driver arrays completely, without terminator. */
    const char *pstrSsid32 = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";
    const char *pstrPsk64  = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    TCHECK(wlan_com_connect(pstrSsid32, pstrPsk64), "connect with a 32-character SSID");
    TCHECK(!memcmp(c->ssid, pstrSsid32, 32), "32-character SSID reaches the driver complete (last character kept)");
    TCHECK(!memcmp(c->password, pstrPsk64, 64), "64-character PSK reaches the driver complete");
    TCHECK(c->scan_method == WIFI_ALL_CHANNEL_SCAN && c->threshold.authmode == WIFI_AUTH_WPA2_PSK,
           "fields behind the credential arrays are intact");
    /* Longer than the driver field (the datapoint holds up to 63 characters). */
    TCHECK(wlan_com_connect("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-too-long", "pw"), "over-long SSID accepted");
    TCHECK(!memcmp(c->ssid, pstrSsid32, 32) && !strcmp((const char *)c->password, "pw") &&
           c->scan_method == WIFI_ALL_CHANNEL_SCAN, "over-long SSID cut to 32 bytes, nothing behind it overwritten");
    TCHECK(wlan_com_connect("open-net", "") && c->password[0] == 0 && !strcmp((const char *)c->ssid, "open-net"),
           "empty password: previous credentials do not linger");

    /* Static addressing. */
    DP_REF(Network_DHCP) = false;
    strcpy(DP_REF(Network_IP_Address), "192.168.1.50");
    strcpy(DP_REF(Network_Subnetmask), "255.255.255.0");
    strcpy(DP_REF(Network_Gateway), "192.168.1.1");
    int slStart = g_mn.dhcpc_start_calls;
    TCHECK(wlan_com_connect("lab-net", "pw"), "connect with static addressing");
    TCHECK(g_mn.dhcpc_stop_calls == 1 && g_mn.dhcpc_start_calls == slStart && g_mn.set_ip_calls == 1 &&
           g_mn.set_ip_last.ip.addr == inet_addr("192.168.1.50") &&
           g_mn.set_ip_last.netmask.addr == inet_addr("255.255.255.0") &&
           g_mn.set_ip_last.gw.addr == inet_addr("192.168.1.1"), "static: DHCP client stopped, ip/mask/gw set");
    TCHECK(g_mn.set_dns_calls == 1 && g_mn.set_dns_last.addr == inet_addr("192.168.1.1"),
           "static: gateway installed as DNS server");
    strcpy(DP_REF(Network_Gateway), "not-an-address");
    TCHECK(wlan_com_connect("lab-net", "pw") && g_mn.set_ip_calls == 1 && g_mn.dhcpc_start_calls == slStart + 1,
           "unresolvable static config: DHCP fallback, device stays reachable");
    DP_REF(Network_IP_Address)[0] = '\0';
    strcpy(DP_REF(Network_Gateway), "192.168.1.1");
    TCHECK(wlan_com_connect("lab-net", "pw") && g_mn.set_ip_calls == 1 && g_mn.dhcpc_start_calls == slStart + 2,
           "empty static address: DHCP fallback");
    DP_REF(Network_DHCP) = true;

    /* Driver errors. */
    g_mn.wifi_set_config_ret = ESP_FAIL;
    int slStarts = g_mn.wifi_start_calls;
    TCHECK(!wlan_com_connect("lab-net", "pw") && g_mn.wifi_start_calls == slStarts, "set_config error: false, not started");
    g_mn.wifi_set_config_ret = ESP_OK;
    g_mn.wifi_start_ret = ESP_FAIL;
    TCHECK(!wlan_com_connect("lab-net", "pw"), "start error: false");
    g_mn.wifi_start_ret = ESP_OK;
}

static void test_events(void)
{
    static int s_slCtx;
    wlan_com_state_cb_set(state_cb, &s_slCtx);
    stub_reset();
    TCHECK(wlan_com_connect("lab-net", "pw"), "connect");
    int slConn = g_mn.wifi_connect_calls;

    mock_event_post(WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    TCHECK(g_mn.wifi_connect_calls == slConn + 1 && s_slCbCalls == 1 && s_eCbState == WLAN_CONNECTING &&
           s_pvCbCtx == &s_slCtx, "STA_START: first association attempt, observer sees CONNECTING");
    TCHECK(!wlan_com_connected_get(), "CONNECTING is not connected");

    /* Failed attempts: escalating backoff. */
    static const unsigned aulExpect[] = { 5000, 10000, 20000, 40000, 80000, 120000, 120000, 120000 };
    bool bOk = true, bRetry = true;
    for (size_t i = 0; i < sizeof aulExpect / sizeof aulExpect[0]; i++) {
        int slBefore = g_mn.wifi_connect_calls;
        disconnect_ev(201);
        if (!g_mn.timer_armed || backoff_ms() != aulExpect[i]) bOk = false;
        if (g_mn.wifi_connect_calls != slBefore) bRetry = false;     /* not from the event task */
        mock_timer_fire();
        if (g_mn.wifi_connect_calls != slBefore + 1) bRetry = false;
    }
    TCHECK(bOk, "backoff 5, 10, 20, 40, 80 s, then capped at 120 s");
    TCHECK(bRetry, "retry is issued by the timer only, one attempt per expiry");
    TCHECK(wlan_com_disconnect_count_get() == 8 && g_stub.publish_count[EVT_WLAN_DISCONNECTED] == 8 &&
           g_stub.publish_payload[0] == 201 && g_stub.publish_len == 1,
           "each loss counted and published with the reason code");
    TCHECK(s_eCbState == WLAN_CONNECTING, "observer stays at CONNECTING");

    /* Success. */
    got_ip_ev("192.168.1.77", "255.255.255.0", "192.168.1.1");
    TCHECK(wlan_com_connected_get() && s_eCbState == WLAN_CONNECTED, "GOT_IP: CONNECTED");
    uint32_t ulIp;
    memcpy(&ulIp, g_stub.publish_payload, sizeof ulIp);
    TCHECK(g_stub.publish_last == EVT_WLAN_CONNECTED && g_stub.publish_len == 4 && ulIp == inet_addr("192.168.1.77"),
           "EVT_WLAN_CONNECTED carries the IPv4 address");
    TCHECK(!strcmp(DP_REF(Network_IP_Address), "192.168.1.77") && !strcmp(DP_REF(Network_Subnetmask), "255.255.255.0") &&
           !strcmp(DP_REF(Network_Gateway), "192.168.1.1"), "effective addressing mirrored into the datapoints");
    got_ip_ev("255.255.255.255", "255.255.255.255", "255.255.255.255");
    TCHECK(!strcmp(DP_REF(Network_IP_Address), "255.255.255.255"), "longest dotted quad fits the datapoint");

    disconnect_ev(8);
    TCHECK(backoff_ms() == 5000 && !wlan_com_connected_get() && s_eCbState == WLAN_CONNECTING,
           "loss after a successful connection: backoff starts at 5 s again");
    disconnect_ev(8);
    TCHECK(backoff_ms() == 10000 && g_mn.timer_armed, "second loss re-arms the single timer with 10 s");

    /* Event without payload (defensive). */
    uint32_t ulDrops = wlan_com_disconnect_count_get();
    mock_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
    TCHECK(wlan_com_disconnect_count_get() == ulDrops + 1 && g_stub.publish_payload[0] == 0,
           "disconnect without event data: reason 0");
    mock_event_post(WIFI_EVENT, 99, NULL);
    TCHECK(wlan_com_disconnect_count_get() == ulDrops + 1, "other WIFI_EVENT ids are ignored");

    /* A new wlan_com_connect resets the backoff. */
    wlan_com_connect("lab-net", "pw");
    disconnect_ev(201);
    TCHECK(backoff_ms() == 5000, "wlan_com_connect resets the backoff");

    /* Power save. */
    wlan_com_ps_low_set(true);
    TCHECK(g_mn.wifi_ps_last == WIFI_PS_MIN_MODEM, "ps_low_set(true): MIN_MODEM");
    wlan_com_ps_low_set(false);
    TCHECK(g_mn.wifi_ps_last == WIFI_PS_NONE, "ps_low_set(false): NONE");
}

static void test_teardown(void)
{
    got_ip_ev("192.168.1.77", "255.255.255.0", "192.168.1.1");
    disconnect_ev(8);                            /* reconnect timer pending */
    stub_reset();
    uint32_t ulDrops = wlan_com_disconnect_count_get();
    int slConn = g_mn.wifi_connect_calls, slStops = g_mn.wifi_stop_calls;
    g_mn.task_delay_total = 0;

    wlan_com_teardown_for_reboot(1000);
    TCHECK(g_mn.wifi_disconnect_calls == 1 && g_mn.wifi_stop_calls == slStops + 1, "teardown: deauth, then driver stop");
    TCHECK(!g_mn.timer_armed, "teardown: pending reconnect timer cancelled");
    TCHECK(g_mn.evgroup_wait_calls == 1 && g_mn.evgroup_wait_ticks == 1000 && g_mn.task_delay_total == 150,
           "teardown: waits for the confirmation (timeout as given) + 150 ms settle");

    disconnect_ev(8);                            /* the confirmation of our own deauth */
    TCHECK(wlan_com_disconnect_count_get() == ulDrops && g_stub.publish_count[EVT_WLAN_DISCONNECTED] == 0,
           "deliberate disconnect: not counted, not published");
    TCHECK(!g_mn.timer_armed && g_mn.wifi_connect_calls == slConn, "deliberate disconnect: no reconnect");
    TCHECK(g_mn.evgroup_bits & 1, "confirmation wakes the teardown waiter");

    /* A later explicit connect re-enables the automatic reconnect. */
    wlan_com_connect("lab-net", "pw");
    disconnect_ev(201);
    TCHECK(g_mn.timer_armed && wlan_com_disconnect_count_get() == ulDrops + 1,
           "after a new connect the reconnect logic is active again");
}

static void test_saved_credentials(void)
{
    char acS[64], acP[65];
    memset(&g_mn.wifi_cfg_stored, 0, sizeof g_mn.wifi_cfg_stored);
    TCHECK(!wlan_com_saved_credentials_get(acS, sizeof acS, acP, sizeof acP), "nothing stored: false");
    TCHECK(!wlan_com_saved_credentials_get(NULL, 64, acP, 65) && !wlan_com_saved_credentials_get(acS, 0, acP, 65) &&
           !wlan_com_saved_credentials_get(acS, 64, NULL, 65) && !wlan_com_saved_credentials_get(acS, 64, acP, 0),
           "NULL / zero-size buffers: false");
    g_mn.wifi_get_config_ret = ESP_FAIL;
    TCHECK(!wlan_com_saved_credentials_get(acS, sizeof acS, acP, sizeof acP), "driver error: false");
    g_mn.wifi_get_config_ret = ESP_OK;

    strcpy((char *)g_mn.wifi_cfg_stored.sta.ssid, "old-net");
    strcpy((char *)g_mn.wifi_cfg_stored.sta.password, "old-psk");
    memset(acS, 'x', sizeof acS); memset(acP, 'x', sizeof acP);
    TCHECK(wlan_com_saved_credentials_get(acS, sizeof acS, acP, sizeof acP) && !strcmp(acS, "old-net") &&
           !strcmp(acP, "old-psk"), "stored credentials returned");

    /* Completely filled driver arrays carry no terminator. */
    memcpy(g_mn.wifi_cfg_stored.sta.ssid, "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345", 32);
    memcpy(g_mn.wifi_cfg_stored.sta.password,
           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64);
    g_mn.wifi_cfg_stored.sta.scan_method = (wifi_scan_method_t)0x41414141;   /* bytes behind the PSK */
    memset(acS, 'x', sizeof acS); memset(acP, 'x', sizeof acP);
    TCHECK(wlan_com_saved_credentials_get(acS, sizeof acS, acP, sizeof acP), "32-character SSID / 64-character PSK stored");
    TCHECK(!strcmp(acS, "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345"),
           "32-character SSID: exactly the SSID, not SSID + password (\"%s\")", acS);
    TCHECK(!strcmp(acP, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"),
           "64-character PSK: exactly the PSK, nothing from the following fields");

    /* Small destination buffers: truncated and terminated. */
    char acS8[8], acP8[8];
    TCHECK(wlan_com_saved_credentials_get(acS8, sizeof acS8, acP8, sizeof acP8) && !strcmp(acS8, "ABCDEFG") &&
           !strcmp(acP8, "0123456"), "small buffers: truncated, terminated");
    char acS1[1] = { 'x' }, acP1[1] = { 'x' };
    TCHECK(wlan_com_saved_credentials_get(acS1, 1, acP1, 1) && acS1[0] == '\0' && acP1[0] == '\0',
           "1-byte buffers: empty strings");
}

int main(void)
{
    stub_reset();
    mock_net_reset();
    dp_init(NULL);
    test_before_init();
    test_init();
    test_connect();
    test_events();
    test_teardown();
    test_saved_credentials();
    return tcheck_summary("wlan_com");
}
