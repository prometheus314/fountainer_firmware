// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =============================================================
 * wlan_com_modul — basic WLAN connection setup.
 *
 * Note on how it works: WLAN does NOT run via its own
 * interrupt and needs no own polling task.
 * ESP-IDF runs the WLAN driver and lwIP in internal FreeRTOS
 * tasks and reports states via the event loop system
 * (WIFI_EVENT / IP_EVENT). This module only registers the
 * event handlers and initiates connect/reconnect.
 * ============================================================= */

/* Link state as seen by this module. DISCONNECTED is only the initial value
 * (before wlan_com_connect); every link loss afterwards reports CONNECTING,
 * because a reconnect is always scheduled (escalating backoff). */
typedef enum {
    WLAN_DISCONNECTED = 0,
    WLAN_CONNECTING,
    WLAN_CONNECTED,        /* IP obtained */
} wlan_state_t;

/* Observer-style callback for state changes (e.g. for task_com). */
/* Runs in the ESP-IDF event task (sys_evt): keep it short, never block, do not
 * start subsystems from it (task_com only gives a semaphore). Single observer;
 * other modules use EVT_WLAN_CONNECTED/DISCONNECTED on the event bus. */
typedef void (*wlan_state_cb_t)(wlan_state_t eState, void *pvCtx);

/* One-time bring-up: netif, default event loop, Wi-Fi driver, STA mode,
 * country DE. Idempotent. Does not connect. Call from main_init. */
bool wlan_com_init(void);
/* Program credentials + addressing (Network_DHCP / static Network_IP_*) and
 * start the STA. Non-blocking; connect/reconnect runs on events. false on an
 * empty SSID or driver error (non-fatal for the device). */
bool wlan_com_connect(const char *pstrSsid, const char *pstrPassword);
/* true while an IP address is held. Lock-free; used as the "link up" probe by
 * task_com, the watchdog reboot gate and local_server. */
bool wlan_com_connected_get(void);

/* Unexpected link losses since boot (each schedules a reconnect); the clean
 * pre-reboot teardown is NOT counted. Feeds the System_Reconnect_Count DP. */
uint32_t wlan_com_disconnect_count_get(void);

/* Power saving: true -> modem sleep (WIFI_PS_MIN_MODEM, radio naps between
 * DTIM beacons); false -> WIFI_PS_NONE (full responsiveness; also used
 * during association, where power save can drop auth/assoc frames). */
void wlan_com_ps_low_set(bool bLow);
/* Legacy credentials persisted by the Wi-Fi driver itself (pre-datapoint
 * firmware); main migrates them once into Network_SSID/Network_Password.
 * false when nothing is stored or before wlan_com_init. */
bool wlan_com_saved_credentials_get(char *pstrSsid, size_t szSsid,
                                    char *pstrPassword, size_t szPassword);
/* Register the (single) state observer; see wlan_state_cb_t for the context. */
void wlan_com_state_cb_set(wlan_state_cb_t pfnCb, void *pvCtx);

/* Complete WLAN shutdown before esp_restart(): disconnect_blocking() plus
 * esp_wifi_stop(). SINGLE place for the safety-relevant reboot sequence, so
 * that every reboot path (command "reboot", OTA apply, ...) tears down
 * identically and the fast post-reboot reconnect is preserved. */
void wlan_com_teardown_for_reboot(uint32_t ulTimeoutMs);
