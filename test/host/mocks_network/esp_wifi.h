// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: Wi-Fi driver subset used by wlan_com.c and link_quality.c.
 * The station config keeps the target field order (ssid[32] directly followed
 * by password[64]) because wlan_com copies from/to these arrays. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum { WIFI_IF_STA = 0 } wifi_interface_t;
typedef enum { WIFI_MODE_NULL = 0, WIFI_MODE_STA } wifi_mode_t;
typedef enum { WIFI_PS_NONE = 0, WIFI_PS_MIN_MODEM } wifi_ps_type_t;
typedef enum { WIFI_AUTH_OPEN = 0, WIFI_AUTH_WEP, WIFI_AUTH_WPA_PSK, WIFI_AUTH_WPA2_PSK } wifi_auth_mode_t;
typedef enum { WIFI_FAST_SCAN = 0, WIFI_ALL_CHANNEL_SCAN } wifi_scan_method_t;
typedef enum { WIFI_COUNTRY_POLICY_AUTO = 0, WIFI_COUNTRY_POLICY_MANUAL } wifi_country_policy_t;

typedef struct { bool capable; bool required; } wifi_pmf_config_t;
typedef struct { int8_t rssi; wifi_auth_mode_t authmode; } wifi_scan_threshold_t;
typedef struct {
    uint8_t               ssid[32];
    uint8_t               password[64];
    wifi_scan_method_t    scan_method;
    bool                  bssid_set;
    uint8_t               bssid[6];
    uint8_t               channel;
    uint16_t              listen_interval;
    wifi_scan_threshold_t threshold;
    wifi_pmf_config_t     pmf_cfg;
} wifi_sta_config_t;
typedef union { wifi_sta_config_t sta; } wifi_config_t;

typedef struct {
    char    cc[3];
    uint8_t schan;
    uint8_t nchan;
    int8_t  max_tx_power;
    wifi_country_policy_t policy;
} wifi_country_t;
typedef struct { int8_t rssi; } wifi_ap_record_t;
typedef struct {
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t bssid[6];
    uint8_t reason;
    int8_t  rssi;
} wifi_event_sta_disconnected_t;
typedef struct { int unused; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { 0 }

enum { WIFI_EVENT_STA_START = 2, WIFI_EVENT_STA_DISCONNECTED = 5 };

esp_err_t esp_wifi_init(const wifi_init_config_t *cfg);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_country(const wifi_country_t *c);
esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *cfg);
esp_err_t esp_wifi_get_config(wifi_interface_t ifx, wifi_config_t *cfg);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t ps);
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);
