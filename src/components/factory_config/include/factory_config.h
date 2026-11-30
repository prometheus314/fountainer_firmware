// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * factory_config — per-device production data (series production).
 *
 * Reads the separate NVS partition "factory" (namespace "device") written
 * by the production station (tools/gen_factory_nvs.py ->
 * factory.bin @0xF40000). The rest of the code NEVER accesses the partition
 * directly, only this interface — so the storage stays replaceable
 * (later e.g. encrypted NVS, eFuse, DS peripheral).
 *
 * If the partition is missing or blank/incomplete, the compiled-in fallback
 * identity applies (bit-exact the former testbed identity) — the same
 * firmware image thus runs unchanged on an existing device without a
 * factory partition (OTA compatibility, ota_0/ota_1 untouched).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#define FACTORY_PART_LABEL "factory"
#define FACTORY_NAMESPACE  "device"

#define FACTORY_STR_MAX    64
#define FACTORY_HOST_MAX   128
#define FACTORY_BEARER_MAX 96
#define FACTORY_KID_MAX    16
#define FACTORY_BATCH_MAX  32
#define FACTORY_DATE_MAX   16
#define FACTORY_PEM_MAX    3072   /* RSA-3072: cert ~1.9 KB, key ~2.5 KB; NVS string limit 4000.
                                   * Only the heap copies on a provisioned device are this
                                   * large — the static record no longer carries 6 kB of PEM. */

/* Device identity record. Mandatory block (read all-or-nothing from the
 * partition): serial, device_id, bearer, hmac_key, hmac_kid. Optional with
 * compiled-in defaults: hw_rev (selects the hal pin map / HW revision),
 * server_host + server_port (connection fallback when the Network_*
 * datapoints are unprovisioned), batch + prod_date (production traceability,
 * informational). client_cert/client_key: per-device mTLS material, only
 * used as a complete pair. Consumers: main.c (identity datapoints, hal),
 * task_com.c (wire identity, auth, TLS), canopen_task.c (0x1018). */
typedef struct {
    bool     from_factory;                  /* false -> compiled-in fallback identity       */
    uint64_t serial;                        /* wire identity, %016llX on the wire          */
    char     device_id[FACTORY_STR_MAX];
    char     hw_rev[FACTORY_STR_MAX];
    char     server_host[FACTORY_HOST_MAX];
    uint16_t server_port;
    char     bearer[FACTORY_BEARER_MAX];
    uint8_t  hmac_key[32];
    char     hmac_kid[FACTORY_KID_MAX];
    char     batch[FACTORY_BATCH_MAX];
    char     prod_date[FACTORY_DATE_MAX];
    const char *client_cert;                /* heap (factory partition) or NULL ->   */
    const char *client_key;                 /* embedded g_tls_* fallbacks     */
} factory_config_t;

/* Call once early during boot (before dp_init/task_com_start). Always
 * returns ESP_OK — missing/broken factory data is NOT a boot error but
 * leads to the fallback identity (from_factory == false). */
esp_err_t factory_config_init(void);

/* Static, process-lifetime instance — pointers into it may be stored
 * directly in long-lived configurations (fp_config_t). */
const factory_config_t *factory_config_get(void);
