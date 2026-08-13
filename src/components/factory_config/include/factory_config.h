// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * factory_config — Geraeteindividuelle Produktionsdaten (Serienfertigung).
 *
 * Liest die separate NVS-Partition "factory" (Namespace "device"), die von
 * der Produktionsstation geschrieben wird (tools/gen_factory_nvs.py ->
 * factory.bin @0xF40000). Der restliche Code greift NIE direkt auf die
 * Partition zu, sondern nur auf diese Schnittstelle — die Speicherung bleibt
 * damit austauschbar (spaeter z. B. verschluesseltes NVS, eFuse, DS-Peripheral).
 *
 * Fehlt die Partition oder ist sie leer/unvollstaendig, gilt die einkompilierte
 * Fallback-Identitaet (bitgenau die bisherige Testbed-Identitaet) — dasselbe
 * Firmware-Image laeuft damit unveraendert auf dem Bestandsgeraet ohne
 * Factory-Partition (OTA-Kompatibilitaet, ota_0/ota_1 unangetastet).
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
#define FACTORY_PEM_MAX    3072   /* RSA-3072: Cert ~1.9 KB, Key ~2.5 KB; NVS-String-Limit 4000.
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
    bool     from_factory;                  /* false -> einkompilierte Fallback-Identitaet */
    uint64_t serial;                        /* Draht-Identitaet, %016llX auf dem Draht     */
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
    const char *client_key;                 /* eingebettete g_tls_*-Fallbacks */
} factory_config_t;

/* Einmal frueh im Boot aufrufen (vor dp_init/task_com_start). Gibt immer
 * ESP_OK zurueck — fehlende/kaputte Factory-Daten sind KEIN Bootfehler,
 * sondern fuehren zur Fallback-Identitaet (from_factory == false). */
esp_err_t factory_config_init(void);

/* Statische, prozesslebenslange Instanz — Pointer daraus duerfen direkt in
 * langlebige Konfigurationen (fp_config_t) uebernommen werden. */
const factory_config_t *factory_config_get(void);
