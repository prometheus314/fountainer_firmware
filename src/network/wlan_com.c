// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "wlan_com.h"
#include "net_utils.h"
#include "datapoints.h"
#include "event_manager.h"
#include "debug.h"

#include <string.h>
#include <stdio.h>
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#define TAG "wlan"
/* GENTLE, escalating reconnect backoff (do not block in the event task):
 * FEW attempts per time, so that the AP does not trigger an anti-DoS/association
 * lockout. Fast (sub-second) retries flood the AP -> it then refuses EVERY
 * association of this device with status-30; a lockout arises that sometimes only
 * an AP restart clears. Therefore start generously, escalate strongly and finish
 * with a long quiet window (up to 2 min) that gives a lockout time to
 * expire: 5,10,20,40,80,120 s … reset to MIN on obtaining an IP. */
#define WLAN_RECONNECT_BACKOFF_MIN_MS  5000
#define WLAN_RECONNECT_BACKOFF_MAX_MS  120000

/* =============================================================
 * wlan_com — WLAN connection setup, event-driven.
 * WLAN driver and lwIP run in ESP-IDF-internal tasks; this
 * module only registers event handlers and initiates connect
 * (no own polling task, non-blocking).
 * ============================================================= */

/* Module state. Written from the ESP-IDF event task (sys_evt), the esp_timer
 * task and the caller of wlan_com_connect()/_disconnect_blocking(); readers are
 * plain loads (single aligned words). Upstream consumers: task_com (state
 * callback -> protocol start), local_server + status LED + link_quality (via
 * EVT_WLAN_* events), main (System_Reconnect_Count), power_mgmt via main.
 *   s_pfnCb/s_pvCbCtx  observer (task_com com_wlan_state_handle) + its context
 *   s_eState           last state passed to set_state()
 *   s_slRetry          consecutive failed attempts (log only)
 *   s_bInited          wlan_com_init() completed
 *   s_hReconnTimer     one-shot backoff timer -> reconn_timer_cb
 *   s_ulBackoffMs      next retry delay (5 s .. 120 s, doubled per failure) */
static wlan_state_cb_t s_pfnCb;
static void           *s_pvCbCtx;
static wlan_state_t    s_eState = WLAN_DISCONNECTED;
static int               s_slRetry = 0;
static bool              s_bInited = false;
static esp_timer_handle_t s_hReconnTimer;
static uint32_t          s_ulBackoffMs = WLAN_RECONNECT_BACKOFF_MIN_MS;
static EventGroupHandle_t s_hEvents;            /* signals STA_DISCONNECTED */
static volatile bool     s_bShutdown = false;   /* clean teardown before reboot in progress */
static uint32_t          s_ulDisconnects = 0;   /* unexpected link losses since boot */
static esp_netif_t      *s_pNetif;              /* STA netif (for static IP config) */
#define WLAN_EVT_DISCONNECTED  (1 << 0)

/* set_state — record the new link state and notify the registered observer.
 *
 * Runs in whichever context produced the transition: the sys_evt task
 * (event_handler) for all live transitions. The observer callback therefore
 * MUST stay short and non-blocking (task_com only gives a semaphore).
 * Called by: event_handler (STA_START, STA_DISCONNECTED, STA_GOT_IP)
 * Calls: s_pfnCb (set via wlan_com_state_cb_set -> task_com com_wlan_state_handle)
 * Related: s_eState (read by wlan_com_connected_get), wlan_state_t
 */
static void set_state(wlan_state_t eState)
{
    s_eState = eState;
    logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "state=%d", (int)eState);
    if (s_pfnCb) s_pfnCb(eState, s_pvCbCtx);
}

/* reconn_timer_cb — fire the next association attempt after the backoff delay.
 *
 * Runs in the esp_timer task. Armed one-shot by event_handler on every
 * STA_DISCONNECTED; stopped by wlan_com_disconnect_blocking() before a reboot.
 * Called by: esp_timer (s_hReconnTimer, created in wlan_com_init)
 * Calls: esp_wifi_connect
 * Related: s_ulBackoffMs (escalation), s_bShutdown (suppresses re-arming)
 */
/* Timer callback: initiates the next connection attempt (outside sys_evt). */
static void reconn_timer_cb(void *pvArg)
{
    (void)pvArg;
    esp_wifi_connect();
}

/* event_handler — the module's single ESP-IDF WIFI_EVENT / IP_EVENT handler.
 *
 * Runs in the ESP-IDF default event loop task (sys_evt, small stack — keep it
 * short, never block, never start heavy subsystems here). Handles:
 *   STA_START        -> state CONNECTING, first esp_wifi_connect()
 *   STA_DISCONNECTED -> wake blocking teardown waiters (event group); unless a
 *                       reboot teardown is in progress: count the loss, publish
 *                       EVT_WLAN_DISCONNECTED (payload uint8_t reason), state
 *                       CONNECTING and arm the escalating backoff timer
 *                       (5 s .. 120 s, doubled per failure).
 *   STA_GOT_IP       -> mirror the effective addressing into the Network_IP_Address/
 *                       _Subnetmask/_Gateway datapoints (under dp_lock), reset the
 *                       backoff, publish EVT_WLAN_CONNECTED (payload uint32_t ip4),
 *                       state CONNECTED.
 * Called by: ESP-IDF event loop (registered in wlan_com_init)
 * Calls: set_state, event_manager_publish, esp_timer_start_once, dp_lock/dp_unlock
 * Related: s_bShutdown (set by wlan_com_disconnect_blocking), s_ulDisconnects
 *          (System_Reconnect_Count via wlan_com_disconnect_count_get), consumers of
 *          EVT_WLAN_*: local_server (start/stop), status LED, logging bridge,
 *          task_com (state callback -> protocol start)
 */
static void event_handler(void *pvArg, esp_event_base_t eBase,
                          int32_t slId, void *pvData)
{
    (void)pvArg;
    if (eBase == WIFI_EVENT && slId == WIFI_EVENT_STA_START) {
        set_state(WLAN_CONNECTING);
        esp_wifi_connect();

    } else if (eBase == WIFI_EVENT && slId == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *pDis = (wifi_event_sta_disconnected_t *)pvData;
        if (pDis)
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                    "Disconnect reason=%d (15=WrongPassword/4WAY, 201=NO_AP, 2=AUTH_EXPIRE)",
                    (int)pDis->reason);
        if (s_hEvents) xEventGroupSetBits(s_hEvents, WLAN_EVT_DISCONNECTED);
        if (s_bShutdown) return;   /* clean teardown before reboot -> no reconnect */
        s_ulDisconnects++;         /* unexpected loss (stability metric) */
        {
            uint8_t ucReason = pDis ? (uint8_t)pDis->reason : 0;
            event_manager_publish(EVT_WLAN_DISCONNECTED, &ucReason, sizeof(ucReason));
        }
        set_state(WLAN_CONNECTING);
        s_slRetry++;
        /* Escalating backoff instead of immediate retry (prevents AP "Association
         * refused"); do NOT block in the event task -> via one-shot timer. */
        logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG,
                "reconnect in %u ms (attempt %d)", (unsigned)s_ulBackoffMs, s_slRetry);
        esp_timer_stop(s_hReconnTimer);
        esp_timer_start_once(s_hReconnTimer, (uint64_t)s_ulBackoffMs * 1000);
        /* double for the next failed attempt (up to MAX). */
        s_ulBackoffMs *= 2;
        if (s_ulBackoffMs > WLAN_RECONNECT_BACKOFF_MAX_MS)
            s_ulBackoffMs = WLAN_RECONNECT_BACKOFF_MAX_MS;

    } else if (eBase == IP_EVENT && slId == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *pEv = (ip_event_got_ip_t *)pvData;
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "connected, IP " IPSTR,
                IP2STR(&pEv->ip_info.ip));
        /* Mirror the EFFECTIVE addressing (DHCP lease or confirmed static)
         * into the Network_* datapoints, so the server always sees it. */
        dp_lock(portMAX_DELAY);
        snprintf(DP_REF(Network_IP_Address), sizeof(DP_REF(Network_IP_Address)),
                 IPSTR, IP2STR(&pEv->ip_info.ip));
        snprintf(DP_REF(Network_Subnetmask), sizeof(DP_REF(Network_Subnetmask)),
                 IPSTR, IP2STR(&pEv->ip_info.netmask));
        snprintf(DP_REF(Network_Gateway), sizeof(DP_REF(Network_Gateway)),
                 IPSTR, IP2STR(&pEv->ip_info.gw));
        dp_unlock();
        s_slRetry = 0;
        s_ulBackoffMs = WLAN_RECONNECT_BACKOFF_MIN_MS;   /* reset backoff */
        {
            uint32_t ulIp = pEv->ip_info.ip.addr;
            event_manager_publish(EVT_WLAN_CONNECTED, &ulIp, sizeof(ulIp));
        }
        set_state(WLAN_CONNECTED);
    }
}

/* Apply the addressing mode from the Network_* datapoints: DHCP client (the
 * default), or a static configuration from Network_IP_Address/Subnetmask/
 * Gateway. The strings may be IP literals or (for future use) DNS names —
 * pre-connect only literals can resolve, so an unresolvable static config
 * falls back to DHCP instead of leaving the device unreachable. */
/* addressing_apply — configure DHCP client vs. static IP on the STA netif.
 *
 * Must run BEFORE esp_wifi_start(): stopping the DHCP client here keeps the
 * esp_netif default handlers from starting it on STA_CONNECTED, so the static
 * ip_info set below becomes effective. Static mode also installs the gateway
 * as DNS server (DHCP would deliver one; static has none otherwise).
 * Called by: wlan_com_connect
 * Calls: net_util_resolve_ip4, esp_netif_dhcpc_start/stop, esp_netif_set_ip_info,
 *        esp_netif_set_dns_info
 * Related: datapoints Network_DHCP, Network_IP_Address, Network_Subnetmask,
 *          Network_Gateway (provisioned by network_config / dp_write); the
 *          effective values are mirrored back on STA_GOT_IP in event_handler
 */
static void addressing_apply(void)
{
    if (!s_pNetif) return;

    if (DP_REF(Network_DHCP)) {
        esp_err_t e = esp_netif_dhcpc_start(s_pNetif);   /* idempotent-ish */
        if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "dhcpc_start err=%d", (int)e);
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "addressing: DHCP");
        return;
    }

    esp_netif_ip_info_t stIp = {0};
    if (!net_util_resolve_ip4(DP_REF(Network_IP_Address), &stIp.ip) ||
        !net_util_resolve_ip4(DP_REF(Network_Subnetmask), &stIp.netmask) ||
        !net_util_resolve_ip4(DP_REF(Network_Gateway),    &stIp.gw)) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "static config unresolvable (ip='%s' mask='%s' gw='%s') -> DHCP fallback",
                DP_REF(Network_IP_Address), DP_REF(Network_Subnetmask),
                DP_REF(Network_Gateway));
        esp_netif_dhcpc_start(s_pNetif);
        return;
    }

    esp_netif_dhcpc_stop(s_pNetif);      /* err if already stopped is fine */
    if (esp_netif_set_ip_info(s_pNetif, &stIp) == ESP_OK)
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "addressing: static " IPSTR
                " gw " IPSTR, IP2STR(&stIp.ip), IP2STR(&stIp.gw));

    /* Static addressing brings NO DNS server (DHCP would). Use the gateway
     * as resolver so a Network_Server DOMAIN still resolves (net_utils). */
    esp_netif_dns_info_t stDns = { .ip = { .type = ESP_IPADDR_TYPE_V4 } };
    stDns.ip.u_addr.ip4 = stIp.gw;
    esp_netif_set_dns_info(s_pNetif, ESP_NETIF_DNS_MAIN, &stDns);
}

/* wlan_com_init — one-time bring-up of netif, default event loop and Wi-Fi driver.
 *
 * Creates the teardown event group and the backoff timer, initialises esp_netif
 * + the default event loop (both are also used by other modules: SNTP, httpd,
 * websocket client), creates the STA netif, inits the Wi-Fi driver, registers
 * event_handler, sets STA mode and forces the DE country table (channels 1-13).
 * Idempotent (second call returns true). Does NOT connect — see wlan_com_connect.
 * Called by: main_init (INIT_STEP, before link_quality_init / task_com_start)
 * Calls: esp_netif_init, esp_event_loop_create_default, esp_wifi_init,
 *        esp_event_handler_instance_register, esp_wifi_set_country
 * Related: s_bInited gates every other API of this module
 */
bool wlan_com_init(void)
{
    if (s_bInited) return true;

    s_hEvents = xEventGroupCreate();
    if (!s_hEvents) return false;

    const esp_timer_create_args_t stTimer = {
        .callback = reconn_timer_cb, .name = "wlan_reconn",
    };
    if (esp_timer_create(&stTimer, &s_hReconnTimer) != ESP_OK) return false;

    if (esp_netif_init() != ESP_OK)                  return false;
    if (esp_event_loop_create_default() != ESP_OK)   return false;
    s_pNetif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK)               return false;

    if (esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
            &event_handler, NULL, NULL) != ESP_OK)   return false;
    if (esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
            &event_handler, NULL, NULL) != ESP_OK)   return false;

    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK)  return false;

    /* Set country/channel range explicitly to DE (channels 1–13). The default
     * after a flash erase is "01" (only 1–11). If the router picks channel 12/13
     * via auto-channel, an ESP limited to 1–11 cannot associate there
     * -> association fails, while already connected devices
     * (which already have the channel) keep running. MANUAL enforces 1–13. */
    wifi_country_t stCountry = {
        .cc = "DE", .schan = 1, .nchan = 13,
        .policy = WIFI_COUNTRY_POLICY_MANUAL,
    };
    esp_wifi_set_country(&stCountry);

    s_bInited = true;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "init");
    return true;
}

/* wlan_com_connect — program credentials + addressing and start the STA.
 *
 * Non-blocking: esp_wifi_start() raises WIFI_EVENT_STA_START, from where
 * event_handler drives connect/reconnect. WPA2-PSK without PMF, all-channel
 * scan (hidden SSIDs), power save OFF during association. Returns false on an
 * empty/NULL SSID or driver error — main treats that as non-fatal (device keeps
 * measuring without network). Resets the backoff and the shutdown flag.
 * Called by: main_init (credentials from wlan_credentials_resolve)
 * Calls: esp_wifi_set_config, addressing_apply, esp_wifi_start, esp_wifi_set_ps
 * Related: datapoints Network_SSID / Network_Password (NVS, provisioned by
 *          network_config_defaults_apply or dp_write); wlan_com_ps_low_set later
 *          toggles the power-save mode set here
 */
bool wlan_com_connect(const char *pstrSsid, const char *pstrPassword)
{
    if (!pstrSsid || !pstrPassword) return false;
    if (pstrSsid[0] == '\0') {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "no SSID configured — WLAN inactive (set datapoint Network_SSID)");
        return false;
    }

    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            /* Associate as a pure WPA2-PSK client: do NOT require/advertise PMF.
             * Together with CONFIG_ESP_WIFI_ENABLE_WPA3_SAE=n the
             * RSNXE/SAE/PMF elements are omitted from the assoc request, on which a
             * WPA2/WPA3-mixed router chokes (permanent status-30 refusal). */
            .pmf_cfg = { .capable = false, .required = false },
            /* All-channel scan with directed probes: required to find a HIDDEN
             * SSID reliably (the AP does not beacon its name), and robust
             * against autochannel moves. */
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
        },
    };
    /* ssid[32]/password[64] need no terminator when completely filled (a
     * 32-character SSID is legal); copying only size-1 bytes cut the last
     * character off such an SSID and the device never associated. */
    memcpy(wifi_config.sta.ssid, pstrSsid,
           strnlen(pstrSsid, sizeof(wifi_config.sta.ssid)));
    memcpy(wifi_config.sta.password, pstrPassword,
           strnlen(pstrPassword, sizeof(wifi_config.sta.password)));

    if (esp_wifi_set_config(WIFI_IF_STA, &wifi_config) != ESP_OK) return false;

    /* Addressing per the Network_* datapoints (DHCP or static), applied
     * BEFORE esp_wifi_start(); IP_EVENT_STA_GOT_IP fires in both modes. */
    addressing_apply();

    s_slRetry     = 0;
    s_bShutdown   = false;                            /* fresh start: no teardown active */
    s_ulBackoffMs = WLAN_RECONNECT_BACKOFF_MIN_MS;    /* backoff fresh */
    if (esp_wifi_start() != ESP_OK) return false;    /* triggers WIFI_EVENT_STA_START */

    /* Power-save OFF: more reliable association + 4-way handshake. The device
     * is mains-powered; WIFI_PS_MIN_MODEM (default) lets the STA sleep between
     * beacons and may miss auth/assoc responses -> repeated
     * failed attempts/unstable connection. Constantly awake = more robust. */
    esp_wifi_set_ps(WIFI_PS_NONE);

    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "connect ssid=%s (PS=none)", pstrSsid);
    return true;                                      /* non-blocking; events take over */
}

/* wlan_com_disconnect_blocking — graceful deauth, waits for STA_DISCONNECTED.
 *
 * Sets s_bShutdown so event_handler neither counts the loss nor re-arms the
 * reconnect timer, stops the timer, sends the disconnect and blocks (up to
 * ulTimeoutMs + 150 ms settle) until the driver confirms. Must be called from a
 * normal task (never from sys_evt — it waits on an event bit set there).
 * Called by: wlan_com_teardown_for_reboot
 * Calls: esp_wifi_disconnect, xEventGroupWaitBits
 * Related: s_hEvents / WLAN_EVT_DISCONNECTED (set in event_handler), s_bShutdown
 */
static void wlan_com_disconnect_blocking(uint32_t ulTimeoutMs)
{
    /* Clean WLAN teardown before a software reboot: send a (under PMF protected)
     * deauth to the AP and wait for the confirmation (STA_DISCONNECTED),
     * so that the frame ACTUALLY goes out (esp_restart() would otherwise choke it).
     * This makes the AP release the 802.11w SA immediately -> after the reboot no
     * "Association refused / comeback time" (otherwise ~3 min). Source: esp-idf #9428. */
    if (!s_bInited) return;
    s_bShutdown = true;                                  /* no more auto-reconnect */
    if (s_hEvents) xEventGroupClearBits(s_hEvents, WLAN_EVT_DISCONNECTED);
    esp_timer_stop(s_hReconnTimer);
    esp_wifi_disconnect();
    if (s_hEvents)
        xEventGroupWaitBits(s_hEvents, WLAN_EVT_DISCONNECTED, pdTRUE, pdFALSE,
                            pdMS_TO_TICKS(ulTimeoutMs));
    vTaskDelay(pdMS_TO_TICKS(150));   /* settle time: frame safely sent */
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "WLAN cleanly disconnected (deauth) before reboot");
}

/* wlan_com_teardown_for_reboot — the ONE pre-restart Wi-Fi shutdown sequence.
 *
 * Graceful deauth (see above) followed by esp_wifi_stop(). Every reboot path is
 * expected to funnel through here so the AP releases the association at once.
 * Called by: main glue_pre_reboot (system_reboot_deferred hook: command "reboot",
 *            Network_Save=2/4, watchdog escalation, trial rollback), ota_run
 *            (ota_task.c) directly before esp_restart()
 * Calls: wlan_com_disconnect_blocking, esp_wifi_stop
 */
void wlan_com_teardown_for_reboot(uint32_t ulTimeoutMs)
{
    wlan_com_disconnect_blocking(ulTimeoutMs);
    esp_wifi_stop();
}

/* wlan_com_connected_get — true while an IP address is held (state CONNECTED).
 *
 * Lock-free probe of s_eState. Used as the "physical link up" gate.
 * Called by: task_com_start, watchdog_table / wd_glue_link_up (WD_SESSION reboot gate),
 *            local_server_init, main glue code
 */
bool wlan_com_connected_get(void) { return s_eState == WLAN_CONNECTED; }

/* wlan_com_disconnect_count_get — unexpected STA_DISCONNECTED events since boot.
 *
 * Excludes the reboot teardown. Monotonic counter; link_quality folds its
 * deltas into the 1-h sliding window, main mirrors it into System_Reconnect_Count.
 * Called by: main_monitor_cycle, link_quality_tick
 */
uint32_t wlan_com_disconnect_count_get(void) { return s_ulDisconnects; }

/* wlan_com_ps_low_set — switch modem power save (MIN_MODEM) on or off.
 *
 * No-op before init. The decision is owned by main's comm_adaptation_apply()
 * (power LOW AND allowed by Net_PS_Override; a POOR link suspends sleeping).
 * Called by: main comm_adaptation_apply (power_mgmt provider radio_ps_low)
 * Calls: esp_wifi_set_ps
 * Related: wlan_com_connect sets WIFI_PS_NONE initially; datapoint Net_PS_Override
 */
void wlan_com_ps_low_set(bool bLow)
{
    if (!s_bInited) return;
    esp_wifi_set_ps(bLow ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "power save -> %s",
            bLow ? "MIN_MODEM" : "NONE");
}

/* wlan_com_saved_credentials_get — read the legacy ESP Wi-Fi NVS credentials.
 *
 * Returns the SSID/password the Wi-Fi driver persisted itself (pre-datapoint
 * firmware). Used once for migration into Network_SSID/Network_Password when
 * those datapoints are still empty. false when none stored or before init.
 * Called by: main wlan_credentials_resolve
 * Calls: esp_wifi_get_config
 * Related: network_config_defaults_apply (the other provisioning source)
 */
bool wlan_com_saved_credentials_get(char *pstrSsid, size_t szSsid,
                                    char *pstrPassword, size_t szPassword)
{
    if (!pstrSsid || szSsid == 0 || !pstrPassword || szPassword == 0) return false;
    if (!s_bInited) return false;

    wifi_config_t stCfg = {0};
    if (esp_wifi_get_config(WIFI_IF_STA, &stCfg) != ESP_OK) return false;
    if (stCfg.sta.ssid[0] == '\0') return false;

    /* The driver arrays carry NO terminator when completely filled (32-char
     * SSID, 64-char PSK): bound the copy by the source array as well, or the
     * SSID copy runs on into the password that follows it in the struct. */
    size_t szN = strnlen((const char *)stCfg.sta.ssid, sizeof(stCfg.sta.ssid));
    if (szN > szSsid - 1) szN = szSsid - 1;
    memcpy(pstrSsid, stCfg.sta.ssid, szN);
    pstrSsid[szN] = '\0';
    szN = strnlen((const char *)stCfg.sta.password, sizeof(stCfg.sta.password));
    if (szN > szPassword - 1) szN = szPassword - 1;
    memcpy(pstrPassword, stCfg.sta.password, szN);
    pstrPassword[szN] = '\0';

    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "verwende gespeicherte ESP-WLAN-Credentials als Fallback: ssid=%s",
            pstrSsid);
    return true;
}

/* wlan_com_state_cb_set — register the single state observer.
 *
 * Only one observer is supported; the callback runs in the sys_evt task (see
 * set_state). Other modules should subscribe to EVT_WLAN_* on the event bus.
 * Called by: task_com_start (com_wlan_state_handle -> wakes com_starter_task)
 * Related: set_state
 */
void wlan_com_state_cb_set(wlan_state_cb_t pfnCb, void *pvCtx)
{
    s_pfnCb  = pfnCb;
    s_pvCbCtx = pvCtx;
}
