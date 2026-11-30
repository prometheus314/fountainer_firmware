// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "ota_task.h"
#include "fountain_proto.h"
#include "wlan_com.h"
#include "task_com.h"
#include "event_manager.h"
#include "link_quality.h"
#include "power_mgmt.h"
#include "system.h"
#include "debug.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "mbedtls/sha256.h"

#define TAG "ota"

/* =============================================================
 * ota_task — signed-firmware update driven by the server's ota_available.
 *
 * Flow: fp_session verifies the ota_available MAC (scope=control) -> task_com
 * cb_on_ota -> ota_start() (still in the WS client task, must not block) ->
 * copies url/version/sha256/size into an ota_job_t and spawns the one-shot
 * "ota" task (ota_run). ota_run streams the image via esp_https_ota (mutual
 * TLS, same PEMs as the session), re-hashes the written slot against the
 * server-attested sha256, and only then calls esp_https_ota_finish() — which
 * also verifies the RSA-3072 signature block (Secure-Boot-v2 scheme, see
 * tools/sign_firmware.py) and activates the boot slot. Success -> clean WLAN
 * teardown + esp_restart(); every non-reboot exit reports ota_status "failed"
 * and hands the session back to normal operation (fountain_proto_ota_failed_note).
 * Gate: a POOR link (link_quality) refuses the download up front (§B4).
 * Related: EVT_OTA_STARTED/APPLIED/FAILED/REJECTED_UNSIGNED (logging bridge),
 *          power_mgmt_activity_note (OTA keeps the device in HIGH power).
 * ============================================================= */

/* Job data copied out of ota_available (the message is gone afterwards). */
typedef struct {
    char strUrl[256];
    char strVersion[32];
    char strSha256[72];
    uint32_t ulSize;
} ota_job_t;

/* str_of — fetch a string member of a cJSON object, NULL if absent/not a string.
 *
 * Called by: ota_start (url, target_version, sha256, version)
 */
static const char *str_of(const cJSON *m, const char *k)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, k);
    return cJSON_IsString(it) ? it->valuestring : NULL;
}

/* ota_verify_sha256 — re-hash the next update partition and compare.
 *
 * Reads ulSize bytes (the server-reported image size) from the partition that
 * esp_https_ota just wrote (esp_ota_get_next_update_partition — the same slot
 * begin() selected) in 4-KiB chunks on the heap and compares the hex digest
 * case-insensitively. Returns false (= reject the image) on a missing/short
 * hash, size 0, size > partition, read error or mismatch.
 * Called by: ota_run (between perform() and finish())
 * Calls: esp_partition_read, mbedtls_sha256_*
 * Related: ota_job_t.strSha256/ulSize (copied from ota_available in ota_start)
 */
/* Checks the SHA-256 of the freshly written update slot against the server-
 * attested hash from ota_available (scope=control). Only this turns pure
 * transmission integrity into real authenticity (Addendum section H). */
static bool ota_verify_sha256(uint32_t ulSize, const char *pstrExpHex)
{
    if (!pstrExpHex || strlen(pstrExpHex) < 64 || ulSize == 0) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "missing/too short sha256 — verification skipped");
        return false;
    }
    const esp_partition_t *pstPart = esp_ota_get_next_update_partition(NULL);
    if (!pstPart || ulSize > pstPart->size) return false;

    uint8_t *pucBuf = malloc(4096);
    if (!pucBuf) return false;

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);             /* 0 = SHA-256 (not 224) */

    bool bOk = true;
    for (uint32_t ulOff = 0; ulOff < ulSize; ) {
        uint32_t ulN = (ulSize - ulOff) > 4096 ? 4096 : (ulSize - ulOff);
        if (esp_partition_read(pstPart, ulOff, pucBuf, ulN) != ESP_OK) { bOk = false; break; }
        mbedtls_sha256_update(&ctx, pucBuf, ulN);
        ulOff += ulN;
    }
    free(pucBuf);

    uint8_t aucDigest[32];
    mbedtls_sha256_finish(&ctx, aucDigest);
    mbedtls_sha256_free(&ctx);
    if (!bOk) return false;

    char strHex[65];
    for (int i = 0; i < 32; ++i) snprintf(strHex + 2 * i, 3, "%02x", aucDigest[i]);
    bool bMatch = (strcasecmp(strHex, pstrExpHex) == 0);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "sha256 %s (actual=%.12s… expected=%.12s…)",
            bMatch ? "OK" : "MISMATCH", strHex, pstrExpHex);
    return bMatch;
}

/* ota_event_version — publish an EVT_OTA_* event carrying the version string.
 *
 * Payload is char[16] (NUL-padded; longer versions are truncated) as the
 * system_events.h contract for EVT_OTA_STARTED/APPLIED/REJECTED_UNSIGNED says.
 * Called by: ota_run
 * Calls: event_manager_publish
 * Related: logging_bridge turns these into LOG_EVT_OTA_* records
 */
static void ota_event_version(system_event_t eEvent, const char *pstrVersion)
{
    char astrVer[16] = {0};
    strncpy(astrVer, pstrVersion, sizeof(astrVer) - 1);
    event_manager_publish(eEvent, astrVer, sizeof(astrVer));
}

/* ota_event_failed — publish EVT_OTA_FAILED with phase + esp_err_t.
 *
 * Phases: 0 = begin, 1 = download, 2 = sha256 verify (err = ESP_ERR_INVALID_CRC).
 * The finish/signature failure publishes EVT_OTA_REJECTED_UNSIGNED instead.
 * Called by: ota_run
 * Calls: event_manager_publish
 * Related: evt_ota_failed_t (system_events.h), LOG_EVT_OTA_FAILED
 */
static void ota_event_failed(uint8_t ucPhase, esp_err_t err)
{
    evt_ota_failed_t stInfo = { .ucPhase = ucPhase, .slEspErr = (int)err };
    event_manager_publish(EVT_OTA_FAILED, &stInfo, sizeof(stInfo));
}

#define OTA_PHASE_FINISH 3   /* ota_fail: finish/signature -> EVT_OTA_REJECTED_UNSIGNED */

/* ota_fail — common failure tail of ota_run (the caller logs the specifics).
 *
 * Aborts the streaming handle (if any), sends ota_status "failed" with the
 * machine-readable code (+ optional detail) and publishes the matching event:
 * phases 0..2 -> EVT_OTA_FAILED (ota_event_failed), OTA_PHASE_FINISH ->
 * EVT_OTA_REJECTED_UNSIGNED (finish() is where the RSA signature block gets
 * verified — an unsigned/badly signed image ends up there).
 * Called by: ota_run
 * Calls: esp_https_ota_abort, fountain_proto_ota_status_send,
 *        ota_event_failed / ota_event_version
 */
static void ota_fail(const ota_job_t *pstJob, esp_https_ota_handle_t hOta,
                     const char *pstrCode, const char *pstrDetail,
                     uint8_t ucPhase, esp_err_t err)
{
    if (hOta) esp_https_ota_abort(hOta);
    fountain_proto_ota_status_send(pstJob->strVersion, "failed", 1, 0,
                                   pstrCode, pstrDetail);
    if (ucPhase == OTA_PHASE_FINISH)
        ota_event_version(EVT_OTA_REJECTED_UNSIGNED, pstJob->strVersion);
    else
        ota_event_failed(ucPhase, err);
}

/* ota_run — body of the one-shot "ota" FreeRTOS task (prio 4, 8 KiB stack).
 *
 * Owns and frees the ota_job_t. Steps: ota_status "downloading" ->
 * esp_https_ota_begin (CA pinning + client cert from task_com_tls_*_get) ->
 * perform loop until complete (progress only logged) -> ota_verify_sha256 ->
 * esp_https_ota_finish (signature check + boot-slot activation) ->
 * ota_status "applied", 500 ms drain, wlan_com_teardown_for_reboot, esp_restart.
 * Every failure path goes through ota_fail (abort, ota_status "failed" with a
 * machine-readable error begin_failed / download_failed / sha256_mismatch /
 * finish_failed, matching event) and falls through to `done`,
 * which calls fountain_proto_ota_failed_note() so the protocol session leaves
 * the negotiated-but-not-running state. Never returns (vTaskDelete).
 * NOTE: the success path bypasses system_reboot_deferred() — the main
 * pre-reboot hook (relay OFF) is not run; only the WLAN teardown is replicated.
 * Called by: FreeRTOS (created in ota_start)
 * Calls: esp_https_ota_*, ota_verify_sha256, fountain_proto_ota_status_send,
 *        fountain_proto_ota_failed_note, ota_fail, ota_event_version,
 *        wlan_com_teardown_for_reboot, esp_restart
 * Related: fp_session (ota_check/ota_available handshake), server FirmwareStore
 */
static void ota_run(void *pvArg)
{
    ota_job_t *pstJob = (ota_job_t *)pvArg;

    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "OTA start v=%s size=%u url=%s",
            pstJob->strVersion, (unsigned)pstJob->ulSize, pstJob->strUrl);
    ota_event_version(EVT_OTA_STARTED, pstJob->strVersion);
    fountain_proto_ota_status_send(pstJob->strVersion, "downloading", 1, 0, NULL, NULL);

    esp_http_client_config_t stHttp = {
        .url               = pstJob->strUrl,
        .timeout_ms        = 30000,
        .keep_alive_enable = true,
        /* https download: CA pinning + mutual TLS with the device cert (the
         * server enforces a client certificate). NULL values (unprovisioned
         * PKI) leave the plaintext-http development fallback intact. */
        .cert_pem          = task_com_tls_ca_get(),
        .client_cert_pem   = task_com_tls_client_cert_get(),
        .client_key_pem    = task_com_tls_client_key_get(),
    };
    esp_https_ota_config_t stOta = { .http_config = &stHttp };

    /* --- Advanced API: stream so we can verify before finish(). --- */
    esp_https_ota_handle_t hOta = NULL;
    esp_err_t err = esp_https_ota_begin(&stOta, &hOta);
    if (err != ESP_OK || hOta == NULL) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "ota_begin failed: %s",
                esp_err_to_name(err));
        ota_fail(pstJob, NULL, "begin_failed", esp_err_to_name(err), 0, err);
        goto done;
    }

    int slImageSize = esp_https_ota_get_image_size(hOta);
    do {
        err = esp_https_ota_perform(hOta);
        int slRead = esp_https_ota_get_image_len_read(hOta);
        uint8_t ucPct = (slImageSize > 0) ? (uint8_t)((int64_t)slRead * 100 / slImageSize) : 0;
        logging(LOG_TARGET_AUTO, DBG_LVL_VERBOSE, TAG, "OTA %d/%d (%u%%)",
                slRead, slImageSize, ucPct);
    } while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(hOta)) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "download incomplete: %s",
                esp_err_to_name(err));
        ota_fail(pstJob, hOta, "download_failed", esp_err_to_name(err), 1, err);
        goto done;
    }

    /* Check the server-attested sha256 against the written slot. */
    if (!ota_verify_sha256(pstJob->ulSize, pstJob->strSha256)) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "sha256 verification failed — discarding image");
        /* abort = do NOT activate the boot slot */
        ota_fail(pstJob, hOta, "sha256_mismatch", NULL, 2, ESP_ERR_INVALID_CRC);
        goto done;
    }

    err = esp_https_ota_finish(hOta);       /* activates the boot slot */
    hOta = NULL;
    if (err == ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "OTA verified & applied -> restart");
        ota_event_version(EVT_OTA_APPLIED, pstJob->strVersion);
        fountain_proto_ota_status_send(pstJob->strVersion, "applied", 1, 100, NULL, NULL);
        /* Reboot through THE common path (core/system): its injected hook
         * (main glue_pre_reboot) shuts the pump task down, forces the relay
         * OFF and does the clean WLAN teardown before esp_restart(). The
         * 500 ms let the ota_status frame leave first. The former direct
         * esp_restart() here bypassed the relay-off hook (fixed 2026-11-04). */
        if (system_reboot_deferred(500)) {
            free(pstJob);
            vTaskDelete(NULL);              /* reboot_task takes over */
        }
        /* Fallback (reboot task could not be created): direct path. */
        vTaskDelay(pdMS_TO_TICKS(500));     /* let ota_status be sent out */
        /* CLEAN WLAN teardown before the reboot: protected deauth + wait for
         * STA_DISCONNECTED, so the AP releases the 802.11w SA immediately.
         * Otherwise the AP keeps the old association and rejects the re-login
         * for minutes after the restart ("comeback time"). Source: esp-idf #9428. */
        wlan_com_teardown_for_reboot(1000);
        esp_restart();
    } else {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "ota_finish failed: %s",
                esp_err_to_name(err));
        ota_fail(pstJob, NULL, "finish_failed", esp_err_to_name(err),
                 OTA_PHASE_FINISH, err);
    }

done:
    /* Every path that ends here did NOT reboot -> hand the session over to
     * normal operation (otherwise it stays in the negotiated-but-not-running
     * limbo until the 180-s session watchdog recovers it). */
    fountain_proto_ota_failed_note();
    free(pstJob);
    vTaskDelete(NULL);
}

/* ota_start — accept a verified ota_available and spawn the download task.
 *
 * CONTEXT: runs inside the WS client task, from fp_session_message_handle via
 * task_com cb_on_ota, i.e. while fp_task's session mutex is HELD. Must return
 * quickly and must not block. Refuses immediately (ota_status "failed",
 * error "link_poor") while link_quality reports POOR; ignores a message without
 * url. Otherwise notes activity for power_mgmt, copies url/target_version/
 * sha256/size into a heap ota_job_t and creates the "ota" task (ota_run).
 * On every refusal path fountain_proto_ota_failed_note() is called so the
 * session resumes normal reports/heartbeats.
 * Called by: task_com cb_on_ota (fp_config_t.on_ota)
 * Calls: link_quality_poor_get, fountain_proto_ota_status_send,
 *        fountain_proto_ota_failed_note, power_mgmt_activity_note, xTaskCreate
 * Related: ota_run, fp_session FP_MSG_OTA_AVAILABLE handling
 */
void ota_start(const cJSON *pstOtaMsg)
{
    /* Link gate (Link_Robustness_v1 §B4): esp_https_ota cannot RESUME — a
     * 1.7-MB download on a poor link burns airtime just to fail. Refuse
     * now; the server re-offers automatically on the next (re)connect. */
    if (link_quality_poor_get()) {
        const char *pstrVer = str_of(pstOtaMsg, "target_version");
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "OTA deferred: link quality POOR (re-offer on next connect)");
        fountain_proto_ota_status_send(pstrVer ? pstrVer : "?", "failed", 1, 0,
                                       "link_poor", NULL);
        fountain_proto_ota_failed_note();
        return;
    }

    power_mgmt_activity_note();   /* OTA = active task: full clock, no PS */
    const char *pstrUrl = str_of(pstOtaMsg, "url");
    if (!pstrUrl) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "ota_available without url — ignored");
        fountain_proto_ota_failed_note();
        return;
    }

    ota_job_t *pstJob = calloc(1, sizeof(*pstJob));
    if (!pstJob) { fountain_proto_ota_failed_note(); return; }

    const char *pstrVer = str_of(pstOtaMsg, "target_version");
    const char *pstrSha = str_of(pstOtaMsg, "sha256");
    const cJSON *pSize  = cJSON_GetObjectItemCaseSensitive(pstOtaMsg, "size");

    snprintf(pstJob->strUrl,     sizeof pstJob->strUrl,     "%s", pstrUrl);
    snprintf(pstJob->strVersion, sizeof pstJob->strVersion, "%s", pstrVer ? pstrVer : "");
    snprintf(pstJob->strSha256,  sizeof pstJob->strSha256,  "%s", pstrSha ? pstrSha : "");
    /* Out-of-range sizes become 0 (= rejected by ota_verify_sha256) instead
     * of an undefined double -> uint32_t conversion. */
    pstJob->ulSize = (cJSON_IsNumber(pSize) && pSize->valuedouble > 0.0 &&
                      pSize->valuedouble <= 4294967295.0)
                         ? (uint32_t)pSize->valuedouble : 0;

    /* Own task — the session must not block. */
    if (xTaskCreate(ota_run, "ota", 8192, pstJob, 4, NULL) != pdPASS) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "OTA task start failed");
        free(pstJob);
        fountain_proto_ota_failed_note();
    }
}
