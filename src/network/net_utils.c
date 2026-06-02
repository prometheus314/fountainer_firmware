// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "net_utils.h"
#include "debug.h"

#include "lwip/netdb.h"
#include "lwip/sockets.h"

#define TAG "net_util"

/* net_util_ip4_from_str — parse a dotted-quad literal; false otherwise.
 *
 * Pure string parsing (esp_netif_str_to_ip4), no network, usable before Wi-Fi.
 * Called by: net_util_resolve_ip4 (fast path)
 */
static bool net_util_ip4_from_str(const char *pstrLiteral, esp_ip4_addr_t *pstOut)
{
    if (!pstrLiteral || !pstrLiteral[0] || !pstOut) return false;
    return esp_netif_str_to_ip4(pstrLiteral, pstOut) == ESP_OK;
}

/* net_util_resolve_ip4 — IPv4 literal or DNS name -> esp_ip4_addr_t.
 *
 * Literals resolve offline; names go through lwIP getaddrinfo (AF_INET), which
 * blocks for the resolver timeout and needs an up link + DNS server. Called
 * pre-connect by wlan_com addressing_apply, where a name therefore fails fast
 * and triggers the DHCP fallback.
 * Called by: wlan_com addressing_apply (static IP/mask/gateway strings)
 * Calls: net_util_ip4_from_str, getaddrinfo/freeaddrinfo
 * Related: datapoints Network_IP_Address/_Subnetmask/_Gateway
 */
bool net_util_resolve_ip4(const char *pstrHostOrIp, esp_ip4_addr_t *pstOut)
{
    if (!pstrHostOrIp || !pstrHostOrIp[0] || !pstOut) return false;

    /* Fast path: dotted-quad literal (works without any network). */
    if (net_util_ip4_from_str(pstrHostOrIp, pstOut)) return true;

    /* DNS name -> lwIP resolver (requires connectivity + configured DNS). */
    const struct addrinfo stHints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *pstRes = NULL;
    int slErr = getaddrinfo(pstrHostOrIp, NULL, &stHints, &pstRes);
    if (slErr != 0 || !pstRes) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "DNS resolve failed for '%s' (err=%d)", pstrHostOrIp, slErr);
        return false;
    }
    const struct sockaddr_in *pstSa = (const struct sockaddr_in *)pstRes->ai_addr;
    pstOut->addr = pstSa->sin_addr.s_addr;
    freeaddrinfo(pstRes);

    logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "resolved '%s' -> " IPSTR,
            pstrHostOrIp, IP2STR(pstOut));
    return true;
}
