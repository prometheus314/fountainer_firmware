// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for factory_config (src/components/factory_config): the real
 * factory_config.c against the in-memory NVS mock, i.e. the parsing of the
 * production partition: fallback identity, the all-or-nothing identity
 * block, optional fields, length limits and the client certificate pair.
 */
#include <stdlib.h>
#include <string.h>

#include "factory_config.h"
#include "nvs.h"
#include "tcheck.h"

#define P FACTORY_PART_LABEL
#define N FACTORY_NAMESPACE

static const uint8_t s_aucKey[32] = {
    0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF,
    0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF };

static void put_str(const char *key, const char *v) { mock_nvs_put(P, N, key, MOCK_NVS_STR, v, strlen(v) + 1); }
static void put_u64(const char *key, uint64_t v)    { mock_nvs_put(P, N, key, MOCK_NVS_U64, &v, sizeof v); }
static void put_u16(const char *key, uint16_t v)    { mock_nvs_put(P, N, key, MOCK_NVS_U16, &v, sizeof v); }
static void del(const char *key) { mock_nvs_entry_t *e = mock_nvs_find(P, N, key); if (e) e->used = false; }

/* The five mandatory keys of a provisioned device. */
static void put_mandatory(void)
{
    put_u64("serial", 0x0000BEEF12345678ULL);
    put_str("device_id", "fnt-0001");
    put_str("hmac_kid", "7");
    put_str("bearer", "prod-bearer");
    mock_nvs_put(P, N, "hmac_key", MOCK_NVS_BLOB, s_aucKey, sizeof s_aucKey);
}

static bool is_fallback(const factory_config_t *c)
{
    bool bKey = true;
    for (int i = 0; i < 32; i++) if (c->hmac_key[i] != i) bKey = false;
    return !c->from_factory && c->serial == 0x000001C0C01FA82AULL &&
           strcmp(c->device_id, "esp32-a1b2c3d4e5f6") == 0 && strcmp(c->hw_rev, "0.10.0") == 0 &&
           strcmp(c->server_host, "192.168.1.12") == 0 && c->server_port == 8443 &&
           strcmp(c->bearer, "testbed-bearer-token-rotate-me") == 0 && strcmp(c->hmac_kid, "1") == 0 &&
           bKey && c->batch[0] == '\0' && c->prod_date[0] == '\0' && !c->client_cert && !c->client_key;
}

static void suite_fallback(void)
{
    const factory_config_t *c = factory_config_get();
    TCHECK(c != NULL && !c->from_factory, "get() is valid before init");

    /* Partition missing (old partition table). */
    mock_nvs_reset();
    g_mock_nvs.part_init_ret = ESP_ERR_NVS_PART_NOT_FOUND;
    TCHECK(factory_config_init() == ESP_OK, "missing partition is not a boot error");
    TCHECK(is_fallback(c), "missing partition -> compiled-in identity");
    TCHECK(g_mock_nvs.open_calls == 0, "namespace not opened when the partition is unavailable");
    TCHECK(g_mock_nvs.flash_erase_calls == 0, "the factory partition is never erased");

    /* Partition present but blank. */
    mock_nvs_reset();
    TCHECK(factory_config_init() == ESP_OK && is_fallback(c), "blank partition -> compiled-in identity");

    /* Open fails although keys exist. */
    mock_nvs_reset();
    put_mandatory();
    g_mock_nvs.fail_open = 1;
    TCHECK(factory_config_init() == ESP_OK && is_fallback(c), "open failure -> compiled-in identity");
}

static void suite_mandatory_block(void)
{
    const factory_config_t *c = factory_config_get();
    static const char *const apcKeys[] = { "serial", "device_id", "hmac_kid", "bearer", "hmac_key" };

    /* Each mandatory key missing in turn: nothing of the block is adopted. */
    for (size_t i = 0; i < sizeof apcKeys / sizeof apcKeys[0]; i++) {
        mock_nvs_reset();
        put_mandatory();
        put_str("hw_rev", "1.1.0");
        del(apcKeys[i]);
        TCHECK(factory_config_init() == ESP_OK && is_fallback(c),
               "without '%s' the whole identity stays the fallback", apcKeys[i]);
    }

    /* HMAC key of the wrong length. */
    mock_nvs_reset();
    put_mandatory();
    mock_nvs_put(P, N, "hmac_key", MOCK_NVS_BLOB, s_aucKey, 16);
    factory_config_init();
    TCHECK(is_fallback(c), "16-byte HMAC key rejected");
    mock_nvs_reset();
    put_mandatory();
    uint8_t aucLong[33] = { 0 };
    mock_nvs_put(P, N, "hmac_key", MOCK_NVS_BLOB, aucLong, sizeof aucLong);
    factory_config_init();
    TCHECK(is_fallback(c), "33-byte HMAC key rejected");

    /* Strings that do not fit their field are rejected, not truncated. */
    char acBig[200];
    memset(acBig, 'x', sizeof acBig);
    mock_nvs_reset();
    put_mandatory();
    acBig[FACTORY_STR_MAX] = '\0';                       /* 64 chars + NUL = 65 bytes */
    put_str("device_id", acBig);
    factory_config_init();
    TCHECK(is_fallback(c), "device_id of 64 chars does not fit -> fallback");
    mock_nvs_reset();
    put_mandatory();
    acBig[FACTORY_STR_MAX - 1] = '\0';                   /* 63 chars: fits exactly */
    put_str("device_id", acBig);
    factory_config_init();
    TCHECK(c->from_factory && strlen(c->device_id) == FACTORY_STR_MAX - 1, "device_id of 63 chars accepted");
    mock_nvs_reset();
    put_mandatory();
    put_str("hmac_kid", "0123456789abcdef");             /* 16 chars: one too many */
    factory_config_init();
    TCHECK(is_fallback(c), "hmac_kid of 16 chars does not fit -> fallback");
    mock_nvs_reset();
    put_mandatory();
    memset(acBig, 'b', sizeof acBig); acBig[FACTORY_BEARER_MAX] = '\0';
    put_str("bearer", acBig);
    factory_config_init();
    TCHECK(is_fallback(c), "bearer of 96 chars does not fit -> fallback");

    /* Wrong type for the serial (string instead of u64). */
    mock_nvs_reset();
    put_mandatory();
    put_str("serial", "0000BEEF12345678");
    factory_config_init();
    TCHECK(is_fallback(c), "serial stored with the wrong type -> fallback");

    /* Read error on one key. */
    mock_nvs_reset();
    put_mandatory();
    g_mock_nvs.fail_get_key = "bearer";
    factory_config_init();
    TCHECK(is_fallback(c), "read error on a mandatory key -> fallback");
}

static void suite_provisioned(void)
{
    const factory_config_t *c = factory_config_get();

    /* Mandatory block only: optional fields keep their defaults. */
    mock_nvs_reset();
    put_mandatory();
    TCHECK(factory_config_init() == ESP_OK, "init with a provisioned partition");
    TCHECK(c->from_factory, "from_factory set");
    TCHECK(c->serial == 0x0000BEEF12345678ULL && strcmp(c->device_id, "fnt-0001") == 0 &&
           strcmp(c->hmac_kid, "7") == 0 && strcmp(c->bearer, "prod-bearer") == 0 &&
           memcmp(c->hmac_key, s_aucKey, 32) == 0, "identity block taken from the partition");
    TCHECK(strcmp(c->hw_rev, "0.10.0") == 0 && strcmp(c->server_host, "192.168.1.12") == 0 &&
           c->server_port == 8443 && c->batch[0] == '\0' && c->prod_date[0] == '\0',
           "missing optional fields keep the defaults");
    TCHECK(!c->client_cert && !c->client_key, "no certificate pair -> NULL (embedded fallback applies)");
    TCHECK(g_mock_nvs.set_calls == 0 && g_mock_nvs.erase_key_calls == 0 && g_mock_nvs.commit_calls == 0,
           "the partition is only read");
    bool bLeak = false;
    for (int i = 0; i < MOCK_NVS_HANDLES; i++) if (g_mock_nvs.h[i].open) bLeak = true;
    TCHECK(!bLeak, "NVS handle closed");

    /* All optional fields. */
    put_str("hw_rev", "1.1.0");
    put_str("server", "pump.example.net");
    put_u16("server_port", 9443);
    put_str("batch", "B-2026-07");
    put_str("prod_date", "2026-07-14");
    factory_config_init();
    TCHECK(strcmp(c->hw_rev, "1.1.0") == 0 && strcmp(c->server_host, "pump.example.net") == 0 &&
           c->server_port == 9443 && strcmp(c->batch, "B-2026-07") == 0 &&
           strcmp(c->prod_date, "2026-07-14") == 0, "optional fields taken from the partition");

    /* Port 0 is not a port; an over-long optional string keeps the default. */
    put_u16("server_port", 0);
    char acHost[FACTORY_HOST_MAX + 8];
    memset(acHost, 'h', sizeof acHost); acHost[FACTORY_HOST_MAX] = '\0';
    put_str("server", acHost);
    factory_config_init();
    TCHECK(c->server_port == 8443, "server_port 0 ignored (default 8443)");
    TCHECK(strcmp(c->server_host, "192.168.1.12") == 0, "over-long server name ignored (default kept)");
    TCHECK(c->from_factory && strcmp(c->hw_rev, "1.1.0") == 0, "other fields unaffected");

    /* An error on a later key must not leak into the handle table either. */
    bLeak = false;
    for (int i = 0; i < MOCK_NVS_HANDLES; i++) if (g_mock_nvs.h[i].open) bLeak = true;
    TCHECK(!bLeak, "NVS handle closed after every init");
}

static void suite_cert_pair(void)
{
    const factory_config_t *c = factory_config_get();
    static char acCert[FACTORY_PEM_MAX + 16], acKey[FACTORY_PEM_MAX + 16];

    /* Only one half present: neither is used. */
    mock_nvs_reset();
    put_mandatory();
    put_str("client_cert", "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");
    factory_config_init();
    TCHECK(c->from_factory && !c->client_cert && !c->client_key, "certificate without key -> pair unused");
    del("client_cert");
    put_str("client_key", "-----BEGIN PRIVATE KEY-----\nBBBB\n-----END PRIVATE KEY-----\n");
    factory_config_init();
    TCHECK(!c->client_cert && !c->client_key, "key without certificate -> pair unused");

    /* Empty strings count as missing. */
    put_str("client_cert", "");
    factory_config_init();
    TCHECK(!c->client_cert && !c->client_key, "empty certificate -> pair unused");

    /* Complete pair. */
    put_str("client_cert", "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");
    factory_config_init();
    TCHECK(c->client_cert && c->client_key, "complete pair -> both pointers set");
    if (c->client_cert && c->client_key) {
        TCHECK(strstr(c->client_cert, "AAAA") && strstr(c->client_key, "BBBB"), "pair contents intact");
        TCHECK(c->client_cert != c->client_key, "two separate buffers");
    }

    /* Largest PEM that fits (3071 chars) and one that does not. */
    memset(acCert, 'C', sizeof acCert); acCert[FACTORY_PEM_MAX - 1] = '\0';
    memset(acKey, 'K', sizeof acKey);   acKey[FACTORY_PEM_MAX - 1] = '\0';
    put_str("client_cert", acCert);
    put_str("client_key", acKey);
    factory_config_init();
    TCHECK(c->client_cert && c->client_key && strlen(c->client_cert) == FACTORY_PEM_MAX - 1 &&
           strlen(c->client_key) == FACTORY_PEM_MAX - 1, "PEM of the maximum size accepted");
    acKey[FACTORY_PEM_MAX - 1] = 'K'; acKey[FACTORY_PEM_MAX] = '\0';
    put_str("client_key", acKey);
    factory_config_init();
    TCHECK(c->from_factory && !c->client_cert && !c->client_key,
           "over-long key -> pair unused, identity still from the partition");

    /* A later boot without factory data must not keep stale pointers. */
    mock_nvs_reset();
    factory_config_init();
    TCHECK(is_fallback(c), "fallback again after the partition was emptied");
}

int main(void)
{
    suite_fallback();
    suite_mandatory_block();
    suite_provisioned();
    suite_cert_pair();
    return tcheck_summary("test_factory_config");
}
