// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/net_utils.c — "IP literal or DNS name" to IPv4.
 * Literals must resolve without touching the resolver (they are parsed before
 * the WLAN is up); names go through getaddrinfo, which is a scripted fake
 * here. Checks argument guards, the fall-through order, result conversion and
 * that every resolver result is freed.
 */
#include <arpa/inet.h>
#include <netdb.h>
#include <string.h>
#include "tcheck.h"
#include "net_utils.h"
#include "mock_net.h"
#include "stubs_common.h"

static uint32_t ip(const char *s) { return inet_addr(s); }

int main(void)
{
    stub_reset();
    mock_net_reset();
    esp_ip4_addr_t st = { .addr = 0xDEADBEEF };

    /* ---- argument guards ---------------------------------------------- */
    TCHECK(!net_util_resolve_ip4(NULL, &st), "NULL string refused");
    TCHECK(!net_util_resolve_ip4("", &st), "empty string refused");
    TCHECK(!net_util_resolve_ip4("192.168.1.1", NULL), "NULL output refused");
    TCHECK(st.addr == 0xDEADBEEF && g_mn.dns_calls == 0, "guards touch neither output nor resolver");

    /* ---- literals: offline fast path ------------------------------------ */
    TCHECK(net_util_resolve_ip4("192.168.1.101", &st) && st.addr == ip("192.168.1.101"),
           "literal 192.168.1.101");
    TCHECK(net_util_resolve_ip4("255.255.255.0", &st) && st.addr == ip("255.255.255.0"),
           "literal netmask");
    TCHECK(net_util_resolve_ip4("0.0.0.0", &st) && st.addr == 0, "literal 0.0.0.0");
    TCHECK(((const uint8_t *)&st.addr)[0] == 0, "result is in network byte order (checked below)");
    net_util_resolve_ip4("10.20.30.40", &st);
    TCHECK(((const uint8_t *)&st.addr)[0] == 10 && ((const uint8_t *)&st.addr)[3] == 40,
           "network byte order: first octet first");
    TCHECK(g_mn.dns_calls == 0, "literals never reach the resolver");

    /* ---- not a literal -> resolver; failure leaves the output alone ------- */
    st.addr = 0x11223344;
    g_mn.dns_ret = EAI_FAIL;
    TCHECK(!net_util_resolve_ip4("gateway.lab.example", &st), "unresolvable name -> false");
    TCHECK(g_mn.dns_calls == 1 && !strcmp(g_mn.dns_last_node, "gateway.lab.example"),
           "name was handed to the resolver");
    TCHECK(st.addr == 0x11223344, "failed lookup leaves the output untouched");
    TCHECK(strstr(g_stub.log_last, "DNS resolve failed") != NULL, "failure is logged");
    TCHECK(g_mn.dns_free_calls == 0, "nothing to free after a failed lookup");

    /* Out-of-range and malformed literals are NOT silently accepted. */
    int calls = g_mn.dns_calls;
    TCHECK(!net_util_resolve_ip4("300.1.1.1", &st), "octet > 255 refused");
    TCHECK(!net_util_resolve_ip4("1.2.3.4.5", &st), "five octets refused");
    TCHECK(!net_util_resolve_ip4("192.168.1.", &st), "trailing dot refused");
    TCHECK(!net_util_resolve_ip4(" 192.168.1.1", &st), "leading blank refused");
    TCHECK(g_mn.dns_calls == calls + 4, "each of them fell through to the resolver");

    /* ---- successful lookup ------------------------------------------------- */
    g_mn.dns_ret = 0;
    g_mn.dns_addr = ip("192.168.1.82");
    st.addr = 0;
    TCHECK(net_util_resolve_ip4("server1.lab.example", &st) && st.addr == ip("192.168.1.82"),
           "resolved name -> address of the first result");
    TCHECK(g_mn.dns_free_calls == 1, "resolver result freed");
    TCHECK(strstr(g_stub.log_last, "192.168.1.82") != NULL, "resolved address is logged");

    /* Resolver says OK but returns no list: must fail, not dereference NULL. */
    g_mn.dns_null_res = true;
    st.addr = 0x55;
    TCHECK(!net_util_resolve_ip4("empty.lab.example", &st) && st.addr == 0x55,
           "success without a result list -> false");
    g_mn.dns_null_res = false;

    /* Longest DNS name the datapoint can hold (63 chars). */
    char acName[64];
    memset(acName, 'a', sizeof acName - 1);
    acName[sizeof acName - 1] = '\0';
    TCHECK(net_util_resolve_ip4(acName, &st) && st.addr == ip("192.168.1.82"), "63-char name");

    return tcheck_summary("net_utils");
}
