// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/ota_task.c — the firmware update flow started by a
 * verified ota_available:
 *   ota_start  gate on a POOR link, missing url, job copy, task creation
 *   ota_run    begin -> download -> SHA-256 of the written slot -> finish ->
 *              reboot, with every failure branch (status frame, event, abort,
 *              session hand-back) and the real SHA-256 over a RAM "partition".
 * esp_https_ota, the partition and the task are mocks (mocks_network); the
 * task body is run synchronously with mock_task_run().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tcheck.h"
#include "cJSON.h"
#include "esp_https_ota.h"
#include "mock_net.h"
#include "ota_task.h"
#include "stubs_common.h"

/* ---- test doubles ------------------------------------------------------------ */
#define MAX_STATUS 8
static struct {
    bool poor;
    int  power_notes, failed_notes, teardown_calls; uint32_t teardown_ms;
    int  status_n;
    struct { char ver[40]; char state[16]; char err[24]; bool has_detail; uint8_t pct; } status[MAX_STATUS];
} t;

bool link_quality_poor_get(void) { return t.poor; }
void power_mgmt_activity_note(void) { t.power_notes++; }
void fountain_proto_ota_failed_note(void) { t.failed_notes++; }
bool fountain_proto_ota_status_send(const char *ver, const char *state, uint8_t attempt,
                                    uint8_t pct, const char *err, const char *detail)
{
    (void)attempt;
    if (t.status_n < MAX_STATUS) {
        snprintf(t.status[t.status_n].ver, sizeof t.status[0].ver, "%s", ver);
        snprintf(t.status[t.status_n].state, sizeof t.status[0].state, "%s", state);
        snprintf(t.status[t.status_n].err, sizeof t.status[0].err, "%s", err ? err : "");
        t.status[t.status_n].has_detail = detail != NULL;
        t.status[t.status_n].pct = pct;
    }
    t.status_n++;
    return true;
}
const char *task_com_tls_ca_get(void)          { return "CA-PEM"; }
const char *task_com_tls_client_cert_get(void) { return "CERT-PEM"; }
const char *task_com_tls_client_key_get(void)  { return "KEY-PEM"; }
void wlan_com_teardown_for_reboot(uint32_t ms) { t.teardown_calls++; t.teardown_ms = ms; }

/* ---- helpers ------------------------------------------------------------------- */

/* SHA-256 test vectors (FIPS 180-2): "abc" and one million 'a'. */
static const char *SHA_ABC  = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
static const char *SHA_1M_A = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
static uint8_t s_aucImage[1000000];

static void reset(void)
{
    memset(&t, 0, sizeof t);
    stub_reset();
    mock_net_reset();
    g_mn.part_data = s_aucImage;
    g_mn.part_data_len = sizeof s_aucImage;
    g_mn.ota_image_size = (int)sizeof s_aucImage;
}
static void start(const char *json)
{
    cJSON *m = cJSON_Parse(json);
    ota_start(m);
    cJSON_Delete(m);
}
/* ota_available for the 1-MB image with the given sha/size text. */
static void start_image(const char *sha, const char *size)
{
    char ac[512];
    snprintf(ac, sizeof ac,
             "{\"type\":\"ota_available\",\"target_version\":\"4.45.0\","
             "\"url\":\"https://srv.example:8443/fw/4.45.0.bin\",\"sha256\":\"%s\",\"size\":%s}",
             sha, size);
    start(ac);
}
static const char *last_state(void) { return t.status_n ? t.status[t.status_n - 1].state : ""; }
static const char *last_err(void)   { return t.status_n ? t.status[t.status_n - 1].err : ""; }

/* A run that must end in the common failure tail. */
static void expect_failed(const char *err, const char *what)
{
    TCHECK(g_mn.task_n == 1, "%s: download task created", what);
    if (g_mn.task_n != 1) return;
    mock_task_run(0);
    TCHECK(!strcmp(last_state(), "failed") && !strcmp(last_err(), err), "%s: ota_status failed / %s", what, err);
    TCHECK(t.failed_notes == 1, "%s: session handed back to normal operation", what);
    TCHECK(g_mn.task_delete_calls == 1 && g_mn.restart_calls == 0 && g_stub.reboot_calls == 0,
           "%s: task ends, no reboot", what);
}

/* ---- tests ----------------------------------------------------------------------- */

static void test_start_gate(void)
{
    reset();
    t.poor = true;
    start_image(SHA_1M_A, "1000000");
    TCHECK(g_mn.task_n == 0, "POOR link: no download task");
    TCHECK(t.status_n == 1 && !strcmp(t.status[0].state, "failed") && !strcmp(t.status[0].err, "link_poor") &&
           !strcmp(t.status[0].ver, "4.45.0"), "POOR link: ota_status failed / link_poor for the offered version");
    TCHECK(t.failed_notes == 1, "POOR link: session handed back");

    reset();
    t.poor = true;
    start("{\"url\":\"https://x/fw.bin\"}");
    TCHECK(t.status_n == 1 && !strcmp(t.status[0].ver, "?"), "POOR link, no target_version: version '?'");

    reset();
    start("{\"target_version\":\"4.45.0\",\"sha256\":\"00\",\"size\":5}");
    TCHECK(g_mn.task_n == 0 && t.failed_notes == 1, "ota_available without url: ignored, session handed back");
    reset();
    start("{\"url\":17}");
    TCHECK(g_mn.task_n == 0 && t.failed_notes == 1, "numeric url: ignored");
    reset();
    start("{\"url\":null}");
    TCHECK(g_mn.task_n == 0 && t.failed_notes == 1, "null url: ignored");

    reset();
    start_image(SHA_1M_A, "1000000");
    TCHECK(g_mn.task_n == 1 && !strcmp(g_mn.tasks[0].name, "ota") && g_mn.tasks[0].prio == 4 &&
           g_mn.tasks[0].stack == 8192, "valid offer: task 'ota', priority 4, 8 KiB stack");
    TCHECK(t.power_notes == 1 && t.failed_notes == 0 && t.status_n == 0,
           "ota_start itself only notes activity (must not block the session)");
    mock_task_run(0);                            /* let the job be freed */

    reset();
    g_mn.task_create_ret = pdFALSE;
    start_image(SHA_1M_A, "1000000");
    TCHECK(g_mn.task_n == 0 && t.failed_notes == 1, "task cannot be created: session handed back (job freed)");
}

static void test_success(void)
{
    reset();
    g_mn.ota_in_progress_steps = 3;
    start_image(SHA_1M_A, "1000000");
    mock_task_run(0);
    TCHECK(!strcmp(g_mn.ota_url, "https://srv.example:8443/fw/4.45.0.bin"), "download from the offered url");
    TCHECK(!strcmp(g_mn.ota_http.cert_pem, "CA-PEM") && !strcmp(g_mn.ota_http.client_cert_pem, "CERT-PEM") &&
           !strcmp(g_mn.ota_http.client_key_pem, "KEY-PEM"), "https download pins the CA and presents the device certificate");
    TCHECK(g_mn.ota_perform_calls == 4, "perform is repeated while the download is in progress");
    TCHECK(g_mn.part_read_calls == 245, "slot re-read in 4-KiB chunks (245 for 1 MB)");
    TCHECK(g_mn.ota_finish_calls == 1 && g_mn.ota_abort_calls == 0, "verified image: finish, no abort");
    TCHECK(t.status_n == 2 && !strcmp(t.status[0].state, "downloading") &&
           !strcmp(t.status[1].state, "applied") && t.status[1].pct == 100 && !strcmp(t.status[1].ver, "4.45.0"),
           "status frames: downloading, applied (100 %%)");
    TCHECK(g_stub.publish_count[EVT_OTA_STARTED] == 1 && g_stub.publish_count[EVT_OTA_APPLIED] == 1 &&
           g_stub.publish_count[EVT_OTA_FAILED] == 0, "events: OTA_STARTED, OTA_APPLIED");
    TCHECK(g_stub.publish_len == 16 && !strcmp((const char *)g_stub.publish_payload, "4.45.0"),
           "event payload: version as char[16]");
    TCHECK(g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 500,
           "reboot through the common deferred path (relay off, WLAN teardown), 500 ms for the status frame");
    TCHECK(g_mn.restart_calls == 0 && t.teardown_calls == 0, "no direct restart when the common path took over");
    TCHECK(t.failed_notes == 0 && g_mn.task_delete_calls == 1, "task ends without handing the session back");

    /* Upper-case digest from the server is accepted. */
    reset();
    char acUpper[65];
    for (int i = 0; i < 65; i++) acUpper[i] = (char)((SHA_1M_A[i] >= 'a' && SHA_1M_A[i] <= 'f') ? SHA_1M_A[i] - 32 : SHA_1M_A[i]);
    start_image(acUpper, "1000000");
    mock_task_run(0);
    TCHECK(!strcmp(last_state(), "applied"), "upper-case sha256 accepted");

    /* Small image inside a larger slot: only `size` bytes are hashed. */
    reset();
    memcpy(s_aucImage, "abc", 3);
    start_image(SHA_ABC, "3");
    mock_task_run(0);
    TCHECK(!strcmp(last_state(), "applied") && g_mn.part_read_calls == 1, "3-byte image: hash over exactly `size` bytes");
    memset(s_aucImage, 'a', sizeof s_aucImage);

    /* Reboot task cannot be created: direct path with the WLAN teardown. */
    reset();
    g_stub.reboot_ret = false;
    start_image(SHA_1M_A, "1000000");
    mock_task_run(0);
    TCHECK(g_stub.reboot_calls == 1 && t.teardown_calls == 1 && t.teardown_ms == 1000 && g_mn.restart_calls == 1,
           "deferred reboot unavailable: WLAN teardown + esp_restart directly");
    TCHECK(g_mn.task_delay_total >= 500, "direct path waits for the status frame first");
    /* esp_restart() never returns on the target; the mock leaves the task right
     * there, so the job the task still owned is released here. */
    free(g_mn.tasks[0].arg);
}

static void test_failures(void)
{
    /* begin */
    reset();
    g_mn.ota_begin_ret = ESP_FAIL;
    start_image(SHA_1M_A, "1000000");
    expect_failed("begin_failed", "begin error");
    TCHECK(g_mn.ota_abort_calls == 0 && g_mn.ota_perform_calls == 0, "begin error: nothing to abort, no download");
    TCHECK(g_stub.publish_last == EVT_OTA_FAILED && g_stub.publish_payload[0] == 0, "begin error: EVT_OTA_FAILED phase 0");
    TCHECK(t.status_n == 2 && t.status[1].has_detail, "begin error: detail text attached");

    reset();
    g_mn.ota_begin_null_handle = true;
    start_image(SHA_1M_A, "1000000");
    expect_failed("begin_failed", "begin without handle");

    /* download */
    reset();
    g_mn.ota_in_progress_steps = 2;
    g_mn.ota_perform_final_ret = ESP_FAIL;
    start_image(SHA_1M_A, "1000000");
    expect_failed("download_failed", "download error");
    TCHECK(g_mn.ota_abort_calls == 1 && g_mn.ota_finish_calls == 0 && g_mn.part_read_calls == 0,
           "download error: aborted, slot neither hashed nor activated");
    evt_ota_failed_t stInfo;
    memcpy(&stInfo, g_stub.publish_payload, sizeof stInfo);
    TCHECK(g_stub.publish_last == EVT_OTA_FAILED && stInfo.ucPhase == 1 && stInfo.slEspErr == ESP_FAIL,
           "download error: EVT_OTA_FAILED phase 1 with the esp_err_t");

    reset();
    g_mn.ota_complete = false;
    start_image(SHA_1M_A, "1000000");
    expect_failed("download_failed", "truncated download");
    TCHECK(g_mn.ota_abort_calls == 1 && g_mn.ota_finish_calls == 0, "truncated download: aborted, not activated");

    /* SHA-256 */
    reset();
    s_aucImage[777777] ^= 0x01;                  /* one flipped bit in the written slot */
    start_image(SHA_1M_A, "1000000");
    expect_failed("sha256_mismatch", "corrupted slot");
    s_aucImage[777777] ^= 0x01;
    TCHECK(g_mn.ota_finish_calls == 0 && g_mn.ota_abort_calls == 1, "corrupted slot: boot slot NOT activated, aborted");
    memcpy(&stInfo, g_stub.publish_payload, sizeof stInfo);
    TCHECK(g_stub.publish_last == EVT_OTA_FAILED && stInfo.ucPhase == 2 && stInfo.slEspErr == ESP_ERR_INVALID_CRC,
           "corrupted slot: EVT_OTA_FAILED phase 2 / INVALID_CRC");

    static const struct { const char *sha; const char *size; const char *what; } ast[] = {
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd1", "1000000", "digest off by one digit" },
        { "cdc76e5c9914fb92", "1000000", "truncated digest" },
        { "", "1000000", "empty digest" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0ff", "1000000", "digest with trailing junk" },
        { "zzc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "1000000", "non-hex digest" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "999999", "size one byte short" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "1000001", "size one byte long" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "0", "size 0" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "-1000000", "negative size" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "1e12", "size beyond 32 bit" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "4294967296", "size 2^32 (would wrap to 0)" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "3000000", "size larger than the partition" },
        { "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "\"1000000\"", "size as a string" },
    };
    for (size_t i = 0; i < sizeof ast / sizeof ast[0]; i++) {
        reset();
        start_image(ast[i].sha, ast[i].size);
        expect_failed("sha256_mismatch", ast[i].what);
        TCHECK(g_mn.ota_finish_calls == 0, "%s: boot slot NOT activated", ast[i].what);
    }

    reset();
    start("{\"target_version\":\"4.45.0\",\"url\":\"https://x/fw.bin\",\"size\":1000000}");
    expect_failed("sha256_mismatch", "offer without sha256");
    TCHECK(g_mn.ota_finish_calls == 0, "offer without sha256: boot slot NOT activated");

    reset();
    g_mn.part_null = true;
    start_image(SHA_1M_A, "1000000");
    expect_failed("sha256_mismatch", "no update partition");

    reset();
    g_mn.part_read_ret = ESP_FAIL;
    start_image(SHA_1M_A, "1000000");
    expect_failed("sha256_mismatch", "flash read error");
    TCHECK(g_mn.ota_finish_calls == 0, "flash read error: boot slot NOT activated");

    /* finish = signature check */
    reset();
    g_mn.ota_finish_ret = ESP_FAIL;
    start_image(SHA_1M_A, "1000000");
    expect_failed("finish_failed", "signature/finish error");
    TCHECK(g_mn.ota_abort_calls == 0, "finish error: handle already consumed, no abort");
    TCHECK(g_stub.publish_last == EVT_OTA_REJECTED_UNSIGNED && g_stub.publish_count[EVT_OTA_FAILED] == 0 &&
           !strcmp((const char *)g_stub.publish_payload, "4.45.0"),
           "finish error: EVT_OTA_REJECTED_UNSIGNED with the version");
}

static void test_field_limits(void)
{
    /* Version longer than the job / event fields: truncated, always terminated. */
    reset();
    g_mn.ota_begin_ret = ESP_FAIL;
    start("{\"target_version\":\"1.2.3-a-very-long-prerelease-tag+build.20261130.0001\","
          "\"url\":\"https://x/fw.bin\",\"sha256\":\"00\",\"size\":1}");
    mock_task_run(0);
    TCHECK(strlen(t.status[0].ver) == 31 && !strncmp(t.status[0].ver, "1.2.3-a-very-long", 17),
           "long version: status frames carry the first 31 characters");
    TCHECK(g_stub.publish_count[EVT_OTA_STARTED] == 1, "long version: OTA_STARTED published");

    reset();
    g_mn.ota_finish_ret = ESP_FAIL;
    char ac[400];
    snprintf(ac, sizeof ac,
             "{\"target_version\":\"1.2.3-0123456789abcdefXYZ\",\"url\":\"https://x/f\",\"sha256\":\"%s\",\"size\":1000000}",
             SHA_1M_A);
    start(ac);
    mock_task_run(0);
    TCHECK(g_stub.publish_last == EVT_OTA_REJECTED_UNSIGNED && g_stub.publish_len == 16 &&
           g_stub.publish_payload[15] == '\0' && !strncmp((const char *)g_stub.publish_payload, "1.2.3-012345678", 15),
           "event payload: version cut to 15 characters + NUL");

    /* Missing target_version: empty string, no crash. */
    reset();
    g_mn.ota_begin_ret = ESP_FAIL;
    start("{\"url\":\"https://x/fw.bin\"}");
    mock_task_run(0);
    TCHECK(t.status_n == 2 && t.status[0].ver[0] == '\0', "offer without target_version: empty version");

    /* 255 characters of url fit the job. */
    reset();
    g_mn.ota_begin_ret = ESP_FAIL;
    static char s_acUrl[600];
    int n = snprintf(s_acUrl, sizeof s_acUrl, "{\"url\":\"https://srv/");
    memset(s_acUrl + n, 'u', 255 - 12);
    strcpy(s_acUrl + n + 255 - 12, "\"}");
    start(s_acUrl);
    mock_task_run(0);
    TCHECK(strlen(g_mn.ota_url) == 255, "255-character url passed on complete");
}

int main(void)
{
    memset(s_aucImage, 'a', sizeof s_aucImage);
    test_start_gate();
    test_success();
    test_failures();
    test_field_limits();
    return tcheck_summary("ota_task");
}
