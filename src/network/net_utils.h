// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include "esp_netif.h"

/* =============================================================
 * net_utils — string address helpers.
 * Converts "IP or domain" strings (as stored in the Network_*
 * datapoints) into the binary IPv4 notation used by esp_netif.
 * ============================================================= */

/* Resolve an IPv4 literal OR a DNS name ("server1.lab.melowsyne.com").
 * Literals succeed offline; DNS names require an established network
 * connection (lwIP getaddrinfo -> the router's DNS). */
bool net_util_resolve_ip4(const char *pstrHostOrIp, esp_ip4_addr_t *pstOut);
