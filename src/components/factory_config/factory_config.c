// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * factory_config — liest die Produktions-NVS-Partition, siehe Header.
 */
#include "factory_config.h"

#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "factory";

/* Module overview — factory_config.c
 *
 * Single reader of the "factory" NVS partition (namespace "device", written
 * by tools/gen_factory_nvs.py at the production station). Fills ONE static
 * factory_config_t at boot; every other module (main.c identity datapoints,
 * task_com.c wire identity + mTLS material, hal.c pin map via hw_rev,
 * canopen_task.c 0x1018 identity, local_protocol.c) reads it through
 * factory_config_get(). No locking needed: written once in main_init before
 * any task starts, read-only afterwards.
 */

/* The process-lifetime instance returned by factory_config_get(). */
static factory_config_t s_stFactory;

/* defaults_set — load the compiled-in fallback identity (legacy testbed device) into s_stFactory.
 *
 * Bitgenau die bisherige Testbed-Identitaet (vorher hartkodiert in
 * task_com.c:388ff und main.c:363) — Verhalten ohne Factory-Partition
 * bleibt identisch zum Bestand.
 * Leaves client_cert/client_key NULL so the PEMs embedded by
 * tools/ensure_network_json.py (certs_gen.c) apply; from_factory stays false.
 * Called by: factory_config_init (always, before the partition is consulted)
 * Related: task_com_tls_client_cert_get/_key_get (fallback chain), hal_pins (hw_rev)
 */
static void defaults_set(void)
{
    memset(&s_stFactory, 0, sizeof s_stFactory);
    s_stFactory.serial = 0x000001C0C01FA82AULL;
    strlcpy(s_stFactory.device_id, "esp32-a1b2c3d4e5f6", sizeof s_stFactory.device_id);
    strlcpy(s_stFactory.hw_rev, "0.10.0", sizeof s_stFactory.hw_rev);
    strlcpy(s_stFactory.server_host, "192.168.1.12", sizeof s_stFactory.server_host);
    s_stFactory.server_port = 8443;
    strlcpy(s_stFactory.bearer, "testbed-bearer-token-rotate-me", sizeof s_stFactory.bearer);
    /* Testbed-HMAC-Key (Golden-Vektor); Produktion: pro Geraet aus der
     * Factory-Partition. TODO Produktions-Haertung: flash-verschluesseltes
     * NVS oder HMAC-eFuse-Block. */
    for (int i = 0; i < 32; i++) s_stFactory.hmac_key[i] = (uint8_t)i;
    strlcpy(s_stFactory.hmac_kid, "1", sizeof s_stFactory.hmac_kid);
    /* client_cert/client_key leer -> eingebettete certs_gen.c-Symbole gelten */
}

/* get_str — read an NVS string key into dst (cap bytes); false if missing/too long/error.
 *
 * On failure dst is left untouched, which is what the optional fields rely
 * on ("missing keeps the default").
 * Called by: factory_config_init
 * Calls: nvs_get_str
 */
static bool get_str(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    return nvs_get_str(h, key, dst, &len) == ESP_OK;
}

/* factory_config_init — populate the identity from the factory partition, else keep the fallback.
 *
 * Order: defaults -> init the "factory" NVS partition (never erased on
 * error: production data is irreproducible) -> open namespace read-only ->
 * mandatory block {serial, device_id, hmac_kid, bearer, hmac_key[32]}
 * all-or-nothing -> optional fields (hw_rev, server, server_port, batch,
 * prod_date) -> client cert/key only as a complete pair. Sets from_factory
 * only when the mandatory block was read. Always returns ESP_OK: a missing
 * or broken partition is not a boot error.
 * Called by: main_init (src/main/main.c), before dp_init/task_com_start/hal_setup
 * Calls: defaults_set, nvs_flash_init_partition, nvs_open_from_partition,
 *        nvs_get_u64/u16/blob, get_str
 * Related: factory_config_get, FACTORY_PART_LABEL/FACTORY_NAMESPACE, tools/gen_factory_nvs.py
 */
esp_err_t factory_config_init(void)
{
    defaults_set();

    esp_err_t e = nvs_flash_init_partition(FACTORY_PART_LABEL);
    if (e != ESP_OK) {
        /* Partition fehlt (alte Tabelle) oder ist defekt: NIEMALS loeschen —
         * die Produktionsdaten sind nicht reproduzierbar. Fallback gilt. */
        ESP_LOGW(TAG, "factory partition unavailable (%s) -> builtin identity",
                 esp_err_to_name(e));
        return ESP_OK;
    }

    nvs_handle_t h;
    if (nvs_open_from_partition(FACTORY_PART_LABEL, FACTORY_NAMESPACE,
                                NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "factory partition blank -> builtin identity");
        return ESP_OK;
    }

    /* Identitaets-/Security-Block all-or-nothing: eine halbe Identitaet ist
     * schlimmer als keine (Geraet wuerde sich mit gemischten Daten melden). */
    uint64_t ullSerial;
    char acId[FACTORY_STR_MAX], acKid[FACTORY_KID_MAX], acBearer[FACTORY_BEARER_MAX];
    uint8_t aucKey[32];
    size_t n = sizeof aucKey;
    bool ok = nvs_get_u64(h, "serial", &ullSerial) == ESP_OK
           && get_str(h, "device_id", acId, sizeof acId)
           && get_str(h, "hmac_kid", acKid, sizeof acKid)
           && get_str(h, "bearer", acBearer, sizeof acBearer)
           && nvs_get_blob(h, "hmac_key", aucKey, &n) == ESP_OK && n == 32;
    if (!ok) {
        ESP_LOGE(TAG, "factory data incomplete -> builtin identity");
        nvs_close(h);
        return ESP_OK;
    }

    s_stFactory.serial = ullSerial;
    strlcpy(s_stFactory.device_id, acId, sizeof s_stFactory.device_id);
    strlcpy(s_stFactory.hmac_kid, acKid, sizeof s_stFactory.hmac_kid);
    strlcpy(s_stFactory.bearer, acBearer, sizeof s_stFactory.bearer);
    memcpy(s_stFactory.hmac_key, aucKey, 32);

    /* Optionale Einzelwerte — fehlend behaelt den jeweiligen Default. */
    get_str(h, "hw_rev", s_stFactory.hw_rev, sizeof s_stFactory.hw_rev);
    get_str(h, "server", s_stFactory.server_host, sizeof s_stFactory.server_host);
    uint16_t usPort;
    if (nvs_get_u16(h, "server_port", &usPort) == ESP_OK && usPort != 0)
        s_stFactory.server_port = usPort;
    get_str(h, "batch", s_stFactory.batch, sizeof s_stFactory.batch);
    get_str(h, "prod_date", s_stFactory.prod_date, sizeof s_stFactory.prod_date);

    /* Zertifikat + Key nur PAARWEISE — einzeln bleibt beides NULL und die
     * eingebetteten Fallbacks gelten (sonst mTLS mit halbem Material).
     * Heap-Kopien statt 2 x 3 kB in der statischen Instanz — auf
     * Geraeten ohne Factory-Zertifikat (Devkit) kostet das Paar nichts; die
     * Zeiger leben prozesslang (fp_config/WS-Client referenzieren sie). */
    char *cert = malloc(FACTORY_PEM_MAX), *key = malloc(FACTORY_PEM_MAX);
    if (cert && key && get_str(h, "client_cert", cert, FACTORY_PEM_MAX) &&
        get_str(h, "client_key", key, FACTORY_PEM_MAX) && cert[0] && key[0]) {
        /* shrink to fit */
        char *c2 = realloc(cert, strlen(cert) + 1), *k2 = realloc(key, strlen(key) + 1);
        s_stFactory.client_cert = c2 ? c2 : cert;
        s_stFactory.client_key  = k2 ? k2 : key;
    } else {
        free(cert); free(key);
        s_stFactory.client_cert = NULL;
        s_stFactory.client_key  = NULL;
    }

    s_stFactory.from_factory = true;
    nvs_close(h);
    ESP_LOGI(TAG, "factory identity loaded: %s (serial %016llX)",
             s_stFactory.device_id, (unsigned long long)s_stFactory.serial);
    return ESP_OK;
}

/* factory_config_get — pointer to the static, process-lifetime identity record.
 *
 * Valid (fallback values) even before factory_config_init ran; pointers into
 * it may be stored in long-lived configs (fp_config_t in task_com.c).
 * Called by: main_init, task_com_start + TLS getters (network/task_com.c),
 *            hal_pins (device/hal.c), canopen_init (device/canopen_task.c),
 *            local_protocol.c
 */
const factory_config_t *factory_config_get(void)
{
    return &s_stFactory;
}
