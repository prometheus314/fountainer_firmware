// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: the esp_netif subset used by net_utils.c and wlan_com.c.
 * esp_netif_str_to_ip4 accepts strict dotted-quad literals only. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct { uint32_t addr; } esp_ip4_addr_t;       /* network byte order */
typedef struct { esp_ip4_addr_t ip, netmask, gw; } esp_netif_ip_info_t;
typedef struct mock_esp_netif esp_netif_t;

#define IPSTR "%d.%d.%d.%d"
#define IP2STR(a) (int)(((const uint8_t *)&(a)->addr)[0]), (int)(((const uint8_t *)&(a)->addr)[1]), \
                  (int)(((const uint8_t *)&(a)->addr)[2]), (int)(((const uint8_t *)&(a)->addr)[3])

#define ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED 0x5003
#define ESP_IPADDR_TYPE_V4 0
typedef enum { ESP_NETIF_DNS_MAIN = 0 } esp_netif_dns_type_t;
typedef struct {
    struct {
        union { esp_ip4_addr_t ip4; } u_addr;
        uint8_t type;
    } ip;
} esp_netif_dns_info_t;

typedef struct {
    esp_netif_t        *esp_netif;
    esp_netif_ip_info_t ip_info;
    bool                ip_changed;
} ip_event_got_ip_t;

esp_err_t    esp_netif_str_to_ip4(const char *src, esp_ip4_addr_t *dst);
esp_err_t    esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_err_t    esp_netif_dhcpc_start(esp_netif_t *n);
esp_err_t    esp_netif_dhcpc_stop(esp_netif_t *n);
esp_err_t    esp_netif_set_ip_info(esp_netif_t *n, const esp_netif_ip_info_t *info);
esp_err_t    esp_netif_set_dns_info(esp_netif_t *n, esp_netif_dns_type_t t,
                                    esp_netif_dns_info_t *dns);
