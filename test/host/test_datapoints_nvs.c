// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the datapoint store (src/components/datapoints) against an
 * in-memory NVS: persistence per key, reboot behaviour, fallbacks at load
 * time, the legacy single-blob migration, flash error paths, catalog
 * consistency and the report builders. Complements test_datapoints.c
 * (validation, atomicity, concurrency on a no-op NVS).
 *
 * A "reboot" is dp_init() again with the NVS content kept.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "datapoints.h"
#include "nvs.h"
#include "tcheck.h"

#define PART "nvs"
#define NS   DP_NVS_NAMESPACE

/* ---- helpers ---------------------------------------------------------------- */
static mock_nvs_entry_t *key_of(const char *pcName)
{
    const dp_desc_t *d = dp_find(pcName);
    char acKey[16];
    if (!d) return NULL;
    snprintf(acKey, sizeof acKey, "d%u", (unsigned)d->nvs_id);
    return mock_nvs_find(PART, NS, acKey);
}
static void put_blob(const char *pcName, const void *pv, size_t n)
{
    const dp_desc_t *d = dp_find(pcName);
    char acKey[16];
    snprintf(acKey, sizeof acKey, "d%u", (unsigned)d->nvs_id);
    mock_nvs_put(PART, NS, acKey, MOCK_NVS_BLOB, pv, n);
}
/* dp_write of one JSON document; returns the result and (optionally) the error code of `name`. */
static bool write_json(const char *pcJson, bool *pbPersisted, const char *pcErrOf, char *pcErr, size_t szErr)
{
    cJSON *in = cJSON_Parse(pcJson), *errs = cJSON_CreateObject();
    bool ok = in && dp_write_batch(in, errs, pbPersisted);
    if (pcErr) {
        const cJSON *e = pcErrOf ? cJSON_GetObjectItem(errs, pcErrOf) : NULL;
        snprintf(pcErr, szErr, "%s", (e && cJSON_IsString(e)) ? e->valuestring : "");
    }
    cJSON_Delete(in); cJSON_Delete(errs);
    return ok;
}
static bool w(const char *pcJson) { return write_json(pcJson, NULL, NULL, NULL, 0); }
static const char *err_of(const char *pcJson, const char *pcName)
{
    static char acErr[40];
    acErr[0] = '\0';
    (void)write_json(pcJson, NULL, pcName, acErr, sizeof acErr);
    return acErr;
}
static void reboot(void) { dp_init(NULL); }
static int nvs_point_count(void)
{
    int n = 0;
    for (size_t i = 0; i < DP_COUNT; i++) if (g_dp[i].persist == DP_NVS) n++;
    return n;
}
static int volatile_point_count(void)
{
    int n = 0;
    for (size_t i = 0; i < DP_COUNT; i++) if (g_dp[i].persist == DP_VOLATILE) n++;
    return n;
}

/* ---- suites ---------------------------------------------------------------- */

/* The catalog (dp_list.def) itself: what the NVS scheme and the wire rely on. */
static void suite_catalog(void)
{
    bool bNames = true, bIds = true, bIdZero = true, bOff = true, bBounds = true, bKey = true, bSize = true;
    for (size_t i = 0; i < DP_COUNT; i++) {
        const dp_desc_t *d = &g_dp[i];
        if (!d->name || !d->name[0] || dp_find(d->name) != d) bNames = false;   /* unique: first match is itself */
        if (d->persist == DP_NVS && d->nvs_id == 0) bIds = false;
        if (d->persist != DP_NVS && d->nvs_id != 0) bIdZero = false;
        char acKey[16];                                                         /* "d<id>" must fit 8 bytes */
        if (snprintf(acKey, sizeof acKey, "d%u", (unsigned)d->nvs_id) >= 8) bKey = false;
        if (d->type > DP_STR || dp_type_size[d->type] == 0) bSize = false;
        if ((size_t)d->off + dp_type_size[d->type] > sizeof(dp_image_t)) bOff = false;
        if (!isnan(d->min) && !isnan(d->max) && d->min > d->max) bBounds = false;
        if (d->deadband < 0.0f) bBounds = false;
        for (size_t k = 0; k < i; k++) {
            const dp_desc_t *o = &g_dp[k];
            if (d->nvs_id && o->nvs_id == d->nvs_id) bIds = false;
            if (d->off < o->off + dp_type_size[o->type] && o->off < d->off + dp_type_size[d->type]) bOff = false;
        }
    }
    TCHECK(bNames, "every point has a unique, non-empty name");
    TCHECK(bIds, "every NVS point has a unique, non-zero NVS id");
    TCHECK(bIdZero, "points that are not persisted carry no NVS id");
    TCHECK(bKey, "NVS keys d<id> fit the key buffer");
    TCHECK(bSize, "every type tag has a size");
    TCHECK(bOff, "slots lie inside the image and do not overlap");
    TCHECK(bBounds, "min <= max and deadband >= 0 everywhere");
    TCHECK(dp_type_size[DP_BOOL] == 1 && dp_type_size[DP_U16] == 2 && dp_type_size[DP_F32] == 4 &&
           dp_type_size[DP_U64] == 8 && dp_type_size[DP_STR] == DP_STR_MAX, "type sizes");
    TCHECK(dp_find(NULL) == NULL && dp_find("") == NULL && dp_find("No_Such_Point") == NULL &&
           dp_find("fon_min_pressure") == NULL, "lookup: NULL / empty / unknown / wrong case -> NULL");
}

static void suite_defaults(void)
{
    mock_nvs_reset();
    reboot();
    TCHECK(mock_nvs_count(PART, NS) == 0, "init on an empty NVS writes nothing");
    TCHECK(DP_REF(Fon_Min_Pressure) == 2.0f && DP_REF(Fon_Max_Pressure) == 3.5f && DP_REF(Fon_Max_On_Time) == 300 &&
           DP_REF(Network_Server_Port) == 8443 && DP_REF(Network_DHCP) == 1 && DP_REF(Can_Bitrate) == 250 &&
           DP_REF(Network_SSID)[0] == '\0', "compiled defaults in the image");
    const char *pcBad = NULL;
    TCHECK(dp_constraints_ok(&g_dp_store.img, &pcBad), "the defaults satisfy the cross-field rules (%s)",
           pcBad ? pcBad : "-");

    /* Every numeric default lies inside its own bounds (else it could never be re-written or re-loaded). */
    bool bIn = true; const char *pcOut = "-";
    for (size_t i = 0; i < DP_COUNT; i++) {
        const dp_desc_t *d = &g_dp[i];
        double v;
        if (d->persist != DP_NVS) continue;
        const uint8_t *p = DP_BASE + d->off;
        switch (d->type) {
            case DP_BOOL: case DP_U8: case DP_ENUM: v = *p; break;
            case DP_I8:  v = *(const int8_t *)p; break;
            case DP_U16: { uint16_t x; memcpy(&x, p, 2); v = x; } break;
            case DP_I16: { int16_t x;  memcpy(&x, p, 2); v = x; } break;
            case DP_U32: { uint32_t x; memcpy(&x, p, 4); v = x; } break;
            case DP_I32: { int32_t x;  memcpy(&x, p, 4); v = x; } break;
            case DP_F32: { float x;    memcpy(&x, p, 4); v = x; } break;
            default: continue;
        }
        if ((!isnan(d->min) && v < d->min) || (!isnan(d->max) && v > d->max)) { bIn = false; pcOut = d->name; }
    }
    TCHECK(bIn, "every default lies inside its min/max (%s)", pcOut);

    /* NVS needs a format: erased once, then initialised again. */
    mock_nvs_reset();
    g_mock_nvs.flash_init_ret[0] = ESP_ERR_NVS_NO_FREE_PAGES;
    reboot();
    TCHECK(g_mock_nvs.flash_erase_calls == 1 && g_mock_nvs.flash_init_calls == 2, "NO_FREE_PAGES: erase + second init");
    mock_nvs_reset();
    g_mock_nvs.flash_init_ret[0] = ESP_ERR_NVS_NEW_VERSION_FOUND;
    reboot();
    TCHECK(g_mock_nvs.flash_erase_calls == 1 && g_mock_nvs.flash_init_calls == 2, "NEW_VERSION_FOUND: erase + second init");
    mock_nvs_reset();
    reboot();
    TCHECK(g_mock_nvs.flash_erase_calls == 0 && g_mock_nvs.flash_init_calls == 1, "normal boot: NVS not erased");
}

static void suite_identity(void)
{
    char acLong[100];
    memset(acLong, 'h', sizeof acLong); acLong[sizeof acLong - 1] = '\0';
    dp_identity_t id = { .serial = 0x0000BEEF12345678ULL, .hw_version = acLong, .sw_version = "4.44.0",
                         .build_ms = 1760000000123ULL };
    mock_nvs_reset();
    dp_init(&id);
    TCHECK(DP_REF(Device_Serial_Number) == id.serial && DP_REF(Device_Build_Version) == id.build_ms,
           "serial and build timestamp from the identity");
    TCHECK(strcmp(DP_REF(Device_SW_Version), "4.44.0") == 0, "software version");
    TCHECK(strlen(DP_REF(Device_HW_Version)) == DP_STR_MAX - 1, "over-long hardware version cut to 63 chars, terminated");

    cJSON *names = cJSON_Parse("[\"Device_Serial_Number\",\"Nope\",\"Device_SW_Version\",42,\"Fon_Max_On_Time\"]");
    cJSON *out = cJSON_CreateObject(), *unk = cJSON_CreateArray();
    int n = dp_read_into(names, out, unk);
    const cJSON *s = cJSON_GetObjectItem(out, "Device_Serial_Number");
    TCHECK(n == 3, "named read returns the 3 known points (%d)", n);
    TCHECK(s && cJSON_IsString(s) && strcmp(s->valuestring, "0000BEEF12345678") == 0,
           "U64 is encoded as a 16-digit upper-case hex string");
    TCHECK(cJSON_GetArraySize(unk) == 1 && strcmp(cJSON_GetArrayItem(unk, 0)->valuestring, "Nope") == 0,
           "unknown name listed, non-string entry ignored");
    const cJSON *t = cJSON_GetObjectItem(out, "Fon_Max_On_Time");
    TCHECK(t && cJSON_IsNumber(t) && t->valuedouble == 300, "U16 as number");
    cJSON_Delete(names); cJSON_Delete(out); cJSON_Delete(unk);

    out = cJSON_CreateObject();
    n = dp_read_into(NULL, out, NULL);
    TCHECK(n == (int)DP_COUNT && cJSON_GetArraySize(out) == (int)DP_COUNT, "read without names returns every point (%d)", n);
    cJSON_Delete(out);
    names = cJSON_CreateArray(); out = cJSON_CreateObject();
    TCHECK(dp_read_into(names, out, NULL) == (int)DP_COUNT, "empty name list = full snapshot");
    cJSON_Delete(names); cJSON_Delete(out);

    /* Identity points are read-only on the wire and not persisted. */
    TCHECK(strcmp(err_of("{\"Device_Serial_Number\":\"1\"}", "Device_Serial_Number"), "read_only") == 0,
           "identity is read-only");
    TCHECK(key_of("Device_Serial_Number") == NULL, "identity is not stored in NVS");
}

/* Type and range checks at write time, one representative per type. */
static void suite_write_checks(void)
{
    mock_nvs_reset();
    reboot();

    /* U8 with catalog bounds 1..16. */
    TCHECK(w("{\"Fon_Max_Starts_Per_Hour\":1}") && DP_REF(Fon_Max_Starts_Per_Hour) == 1, "U8: lower bound accepted");
    TCHECK(w("{\"Fon_Max_Starts_Per_Hour\":16}") && DP_REF(Fon_Max_Starts_Per_Hour) == 16, "U8: upper bound accepted");
    TCHECK(strcmp(err_of("{\"Fon_Max_Starts_Per_Hour\":0}", "Fon_Max_Starts_Per_Hour"), "out_of_range") == 0,
           "U8: below min rejected");
    TCHECK(strcmp(err_of("{\"Fon_Max_Starts_Per_Hour\":17}", "Fon_Max_Starts_Per_Hour"), "out_of_range") == 0,
           "U8: above max rejected");
    TCHECK(strcmp(err_of("{\"Fon_Max_Starts_Per_Hour\":\"5\"}", "Fon_Max_Starts_Per_Hour"), "type_mismatch") == 0,
           "U8: string rejected");
    TCHECK(strcmp(err_of("{\"Fon_Max_Starts_Per_Hour\":true}", "Fon_Max_Starts_Per_Hour"), "type_mismatch") == 0,
           "U8: bool rejected");
    TCHECK(strcmp(err_of("{\"Fon_Max_Starts_Per_Hour\":null}", "Fon_Max_Starts_Per_Hour"), "type_mismatch") == 0,
           "U8: null rejected");
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 16, "rejected writes left the value alone");
    TCHECK(w("{\"Fon_Max_Starts_Per_Hour\":7.9}") && DP_REF(Fon_Max_Starts_Per_Hour) == 7, "U8: fraction truncated");

    /* I16 with negative range. */
    TCHECK(w("{\"Fon_Sensor_Offset\":-5000}") && DP_REF(Fon_Sensor_Offset) == -5000, "I16: negative bound accepted");
    TCHECK(w("{\"Fon_Sensor_Offset\":5000}") && DP_REF(Fon_Sensor_Offset) == 5000, "I16: positive bound accepted");
    TCHECK(strcmp(err_of("{\"Fon_Sensor_Offset\":-5001}", "Fon_Sensor_Offset"), "out_of_range") == 0, "I16: below min");
    TCHECK(strcmp(err_of("{\"Fon_Sensor_Offset\":40000}", "Fon_Sensor_Offset"), "out_of_range") == 0, "I16: above max");

    /* U16: catalog max equals the type max; beyond it must not wrap. */
    TCHECK(w("{\"Fon_Pressure_Drop_Rate\":65535}") && DP_REF(Fon_Pressure_Drop_Rate) == 65535, "U16: 65535 accepted");
    TCHECK(strcmp(err_of("{\"Fon_Pressure_Drop_Rate\":65536}", "Fon_Pressure_Drop_Rate"), "out_of_range") == 0,
           "U16: 65536 rejected (no wrap to 0)");
    TCHECK(strcmp(err_of("{\"Fon_Pressure_Drop_Rate\":-1}", "Fon_Pressure_Drop_Rate"), "out_of_range") == 0,
           "U16: -1 rejected (no wrap to 65535)");
    TCHECK(DP_REF(Fon_Pressure_Drop_Rate) == 65535, "value unchanged after the rejects");

    /* F32 with bounds, and unbounded (NAN/NAN). */
    TCHECK(w("{\"Fon_Filter_Alpha\":0.01}") && fabsf(DP_REF(Fon_Filter_Alpha) - 0.01f) < 1e-6f, "F32: lower bound accepted");
    TCHECK(strcmp(err_of("{\"Fon_Filter_Alpha\":0.009}", "Fon_Filter_Alpha"), "out_of_range") == 0, "F32: below min");
    TCHECK(strcmp(err_of("{\"Fon_Filter_Alpha\":1.001}", "Fon_Filter_Alpha"), "out_of_range") == 0, "F32: above max");
    TCHECK(w("{\"Fon_Sensor_Scale\":-2.5}") && DP_REF(Fon_Sensor_Scale) == -2.5f, "F32 without bounds: negative accepted");
    TCHECK(w("{\"Fon_Sensor_Scale\":1.0}"), "F32 without bounds: restore");

    /* BOOL needs a JSON bool. */
    TCHECK(w("{\"Network_DHCP\":false}") && DP_REF(Network_DHCP) == 0, "BOOL: false");
    TCHECK(strcmp(err_of("{\"Network_DHCP\":1}", "Network_DHCP"), "type_mismatch") == 0, "BOOL: number rejected");
    TCHECK(strcmp(err_of("{\"Network_DHCP\":\"true\"}", "Network_DHCP"), "type_mismatch") == 0, "BOOL: string rejected");
    TCHECK(w("{\"Network_DHCP\":true}") && DP_REF(Network_DHCP) == 1, "BOOL: true");

    /* STR: 63 chars fit, 64 do not; never truncated silently. */
    char acJson[160], acS[80];
    memset(acS, 's', sizeof acS);
    acS[DP_STR_MAX - 1] = '\0';
    snprintf(acJson, sizeof acJson, "{\"Network_SSID\":\"%s\"}", acS);
    TCHECK(w(acJson) && strlen(DP_REF(Network_SSID)) == DP_STR_MAX - 1, "STR: 63 chars accepted");
    acS[DP_STR_MAX - 1] = 's'; acS[DP_STR_MAX] = '\0';
    snprintf(acJson, sizeof acJson, "{\"Network_SSID\":\"%s\"}", acS);
    TCHECK(strcmp(err_of(acJson, "Network_SSID"), "too_long") == 0, "STR: 64 chars rejected as too_long");
    TCHECK(strlen(DP_REF(Network_SSID)) == DP_STR_MAX - 1, "STR: previous value kept");
    TCHECK(strcmp(err_of("{\"Network_SSID\":5}", "Network_SSID"), "type_mismatch") == 0, "STR: number rejected");
    TCHECK(w("{\"Network_SSID\":\"\"}") && DP_REF(Network_SSID)[0] == '\0', "STR: empty string accepted");
    TCHECK(w("{\"Network_SSID\":\"short\"}") && strcmp(DP_REF(Network_SSID), "short") == 0 &&
           DP_REF(Network_SSID)[6] == '\0', "STR: shorter value replaces the longer one cleanly");

    /* Cross-field rule names the offending point; nothing is applied. */
    TCHECK(strcmp(err_of("{\"Can_Bitrate\":300}", "Can_Bitrate"), "constraint_violation") == 0,
           "bitrate outside the preset list -> constraint_violation");
    TCHECK(DP_REF(Can_Bitrate) == 250, "bitrate unchanged");
    TCHECK(w("{\"Can_Bitrate\":1000}") && w("{\"Can_Bitrate\":10}") && w("{\"Can_Bitrate\":250}"), "preset bitrates accepted");
    TCHECK(strcmp(err_of("{\"Fon_Min_Pressure\":3.5}", "Fon_Max_Pressure"), "constraint_violation") == 0,
           "min == max pressure violates the ordering");
    TCHECK(w("{\"Fon_Min_Pressure\":3.6,\"Fon_Max_Pressure\":4.0}") && DP_REF(Fon_Min_Pressure) == 3.6f,
           "both limits moved together in one batch are accepted");
    TCHECK(w("{\"Fon_Min_Pressure\":2.0,\"Fon_Max_Pressure\":3.5}"), "restore");

    /* Empty and malformed batches. */
    cJSON *o = cJSON_CreateObject();
    TCHECK(dp_write_batch(o, NULL, NULL), "empty batch succeeds (errors/persisted pointers optional)");
    cJSON_Delete(o);
    o = cJSON_Parse("{\"Nope\":1}");
    TCHECK(!dp_write_batch(o, NULL, NULL), "unknown name rejected without an errors object");
    cJSON_Delete(o);
}

static void suite_persistence(void)
{
    bool bPersisted = false;
    mock_nvs_reset();
    reboot();

    TCHECK(write_json("{\"Fon_Max_Starts_Per_Hour\":12,\"Fon_Sensor_Offset\":-77,\"Fon_Max_Pressure\":3.75,"
                      "\"Network_SSID\":\"garden\",\"Network_DHCP\":false,\"Fon_Event_Label\":3}",
                      &bPersisted, NULL, NULL, 0) && bPersisted, "batch applied and persisted");
    TCHECK(mock_nvs_count(PART, NS) == nvs_point_count(), "one NVS key per persisted point (%d of %d)",
           mock_nvs_count(PART, NS), nvs_point_count());
    mock_nvs_entry_t *e = key_of("Fon_Max_Starts_Per_Hour");
    TCHECK(e && e->type == MOCK_NVS_BLOB && e->len == 1 && e->data[0] == 12, "U8 stored as a 1-byte blob under d<id>");
    e = key_of("Fon_Sensor_Offset");
    int16_t ss = 0; if (e) memcpy(&ss, e->data, 2);
    TCHECK(e && e->len == 2 && ss == -77, "I16 stored as a 2-byte blob");
    e = key_of("Network_SSID");
    TCHECK(e && e->len == DP_STR_MAX && strcmp((const char *)e->data, "garden") == 0, "STR stored as a 64-byte blob");
    TCHECK(key_of("Fon_Event_Label") == NULL && key_of("Fon_Current_Pressure") == NULL, "volatile points are not stored");
    TCHECK(g_mock_nvs.commit_calls >= 1, "save ends with a commit");
    bool bLeak = false;
    for (int i = 0; i < MOCK_NVS_HANDLES; i++) if (g_mock_nvs.h[i].open) bLeak = true;
    TCHECK(!bLeak, "no NVS handle left open");

    /* Reboot: stored values override the defaults, everything else is default again. */
    DP_REF(Fon_Current_Pressure) = 2.5f;
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 12 && DP_REF(Fon_Sensor_Offset) == -77 &&
           DP_REF(Fon_Max_Pressure) == 3.75f && strcmp(DP_REF(Network_SSID), "garden") == 0 &&
           DP_REF(Network_DHCP) == 0, "values survive a reboot");
    TCHECK(DP_REF(Fon_Min_Pressure) == 2.0f && DP_REF(Network_Server_Port) == 8443, "untouched points keep their default");
    TCHECK(DP_REF(Fon_Event_Label) == 0 && DP_REF(Fon_Current_Pressure) == 0.0f, "volatile points start at zero");

    /* A rejected batch must not touch NVS. */
    int iSets = g_mock_nvs.set_calls, iOpens = g_mock_nvs.open_calls;
    TCHECK(!w("{\"Fon_Max_Starts_Per_Hour\":3,\"Fon_Sensor_Offset\":99999}"), "batch with one bad value rejected");
    TCHECK(g_mock_nvs.set_calls == iSets && g_mock_nvs.open_calls == iOpens, "rejected batch: no NVS access");
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 12, "rejected batch: RAM unchanged");

    /* Read-only NVS points (network backup) are saved by dp_config_save and reloaded. */
    DP_REF(Backup_Server_Port) = 9443;
    strcpy(DP_REF(Backup_SSID), "old-net");
    TCHECK(dp_config_save() == ESP_OK, "explicit save");
    reboot();
    TCHECK(DP_REF(Backup_Server_Port) == 9443 && strcmp(DP_REF(Backup_SSID), "old-net") == 0,
           "read-only NVS points persist through dp_config_save");
    TCHECK(strcmp(err_of("{\"Backup_Server_Port\":1}", "Backup_Server_Port"), "read_only") == 0,
           "...and stay read-only on the wire");
}

static void suite_save_failures(void)
{
    bool bPersisted = true;
    mock_nvs_reset();
    reboot();

    /* NVS cannot be opened: RAM applied, caller is told. */
    g_mock_nvs.fail_open = 1;
    TCHECK(write_json("{\"Fon_Max_Starts_Per_Hour\":9}", &bPersisted, NULL, NULL, 0), "write succeeds in RAM");
    TCHECK(!bPersisted, "open failure reported as not persisted");
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 9 && mock_nvs_count(PART, NS) == 0, "RAM value applied, NVS empty");
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 10, "after a reboot the unsaved value is gone (default 10)");

    /* A write fails half way: error returned, handle closed, no commit. */
    DP_REF(Fon_Max_Starts_Per_Hour) = 11;
    g_mock_nvs.set_ok_first = 5; g_mock_nvs.fail_set = 1;
    int iCommits = g_mock_nvs.commit_calls;
    TCHECK(dp_config_save() == ESP_FAIL, "save returns the NVS write error");
    TCHECK(g_mock_nvs.commit_calls == iCommits, "no commit after a failed write");
    TCHECK(mock_nvs_count(PART, NS) == 5, "save stopped at the failing key (%d written)", mock_nvs_count(PART, NS));
    bool bLeak = false;
    for (int i = 0; i < MOCK_NVS_HANDLES; i++) if (g_mock_nvs.h[i].open) bLeak = true;
    TCHECK(!bLeak, "handle closed on the error path");

    /* Commit fails. */
    g_mock_nvs.fail_commit = 1;
    bPersisted = true;
    TCHECK(write_json("{\"Fon_Max_Starts_Per_Hour\":13}", &bPersisted, NULL, NULL, 0) && !bPersisted,
           "commit failure reported as not persisted");
    TCHECK(dp_config_save() == ESP_OK, "next save works");
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 13, "value persisted by the retry");

    /* A partial NVS set (only some keys present) loads what is there. */
    mock_nvs_reset();
    uint16_t usPort = 9000;
    put_blob("Network_Server_Port", &usPort, sizeof usPort);
    reboot();
    TCHECK(DP_REF(Network_Server_Port) == 9000 && DP_REF(Fon_Max_On_Time) == 300, "missing keys keep their default");
}

/* Stored values that no longer fit the catalog fall back to the default. */
static void suite_load_fallbacks(void)
{
    mock_nvs_reset();
    uint8_t  ucBig = 200;           /* Fon_Max_Starts_Per_Hour: 1..16 */
    uint8_t  ucZero = 0;
    uint32_t ulWide = 1234;         /* stored as 4 bytes where the point is U16 */
    float    fNeg = -1.0f;          /* Fon_Min_Pressure: 0..10 */
    float    fOk = 2.25f;
    int16_t  ssOut = 6000;          /* Fon_Sensor_Offset: -5000..5000 */
    uint8_t  aucStr[DP_STR_MAX];
    memset(aucStr, 'Z', sizeof aucStr);         /* no terminator at all */

    put_blob("Fon_Max_Starts_Per_Hour", &ucBig, 1);
    put_blob("Fon_Max_On_Time", &ulWide, 4);
    put_blob("Fon_Min_Pressure", &fNeg, 4);
    put_blob("Fon_Sensor_Offset", &ssOut, 2);
    put_blob("Network_SSID", aucStr, sizeof aucStr);
    put_blob("Network_Server", "x", 2);         /* wrong size for a STR */
    put_blob("Fon_Max_Pressure", &fOk, 4);
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 10, "stored value above max -> default");
    TCHECK(DP_REF(Fon_Max_On_Time) == 300, "stored size 4 for a U16 -> default");
    TCHECK(DP_REF(Fon_Min_Pressure) == 2.0f, "stored float below min -> default");
    TCHECK(DP_REF(Fon_Sensor_Offset) == 0, "stored I16 above max -> default");
    TCHECK(strlen(DP_REF(Network_SSID)) == DP_STR_MAX - 1, "unterminated stored string is terminated at load");
    TCHECK(DP_REF(Network_Server)[0] == '\0', "short blob for a STR -> default (empty)");
    TCHECK(DP_REF(Fon_Max_Pressure) == 2.25f, "valid neighbours are still loaded");

    /* Boundary values are accepted at load. */
    mock_nvs_reset();
    uint8_t ucMax = 16;
    put_blob("Fon_Max_Starts_Per_Hour", &ucMax, 1);
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 16, "stored value == max is loaded");
    mock_nvs_reset();
    put_blob("Fon_Max_Starts_Per_Hour", &ucZero, 1);
    reboot();
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 10, "stored value below min -> default");

    /* A key of another NVS type (not a blob) is ignored. */
    mock_nvs_reset();
    uint16_t usPort = 1;
    char acKey[16];
    snprintf(acKey, sizeof acKey, "d%u", (unsigned)dp_find("Network_Server_Port")->nvs_id);
    mock_nvs_put(PART, NS, acKey, MOCK_NVS_U16, &usPort, sizeof usPort);
    reboot();
    TCHECK(DP_REF(Network_Server_Port) == 8443, "key of the wrong NVS type -> default");

    /* Read error on one key: that point keeps its default, the rest loads. */
    mock_nvs_reset();
    put_blob("Fon_Max_Starts_Per_Hour", &ucMax, 1);
    usPort = 7000;
    put_blob("Network_Server_Port", &usPort, 2);
    snprintf(acKey, sizeof acKey, "d%u", (unsigned)dp_find("Fon_Max_Starts_Per_Hour")->nvs_id);
    g_mock_nvs.fail_get_key = acKey;
    reboot();
    g_mock_nvs.fail_get_key = NULL;
    TCHECK(DP_REF(Fon_Max_Starts_Per_Hour) == 10 && DP_REF(Network_Server_Port) == 7000,
           "read error on one key does not stop the load");
}

/* Legacy single-blob config ("ver" + "cfg") from firmware before the per-key store. */
static void suite_legacy_blob(void)
{
    /* Region of the image the old blob covered: first..last NVS point. */
    uint32_t lo = UINT32_MAX, hi = 0;
    for (size_t i = 0; i < DP_COUNT; i++) {
        if (g_dp[i].persist != DP_NVS) continue;
        if (g_dp[i].off < lo) lo = g_dp[i].off;
        if (g_dp[i].off + dp_type_size[g_dp[i].type] > hi) hi = g_dp[i].off + dp_type_size[g_dp[i].type];
    }
    const size_t szRegion = hi - lo;
    static uint8_t aucBlob[sizeof(dp_image_t)];
    uint16_t usVer;

    /* Build a matching blob from a defaults image with two changed values. */
    mock_nvs_reset();
    reboot();
    DP_REF(Fon_Max_On_Time) = 444;
    strcpy(DP_REF(Network_Server), "legacy.example.net");
    memcpy(aucBlob, DP_BASE + lo, szRegion);

    mock_nvs_reset();
    usVer = DP_CFG_VERSION;
    mock_nvs_put(PART, NS, "ver", MOCK_NVS_U16, &usVer, sizeof usVer);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, szRegion);
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 444 && strcmp(DP_REF(Network_Server), "legacy.example.net") == 0,
           "matching legacy blob is adopted");
    TCHECK(!mock_nvs_find(PART, NS, "cfg") && !mock_nvs_find(PART, NS, "ver"), "legacy keys erased after adoption");
    mock_nvs_entry_t *e = key_of("Fon_Max_On_Time");
    uint16_t us = 0; if (e) memcpy(&us, e->data, 2);
    TCHECK(e && us == 444 && mock_nvs_count(PART, NS) == nvs_point_count(), "content re-saved per key");
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 444, "adopted value survives the next reboot (now per key)");

    /* Other layout version: discarded, defaults apply. */
    mock_nvs_reset();
    usVer = DP_CFG_VERSION - 1;
    mock_nvs_put(PART, NS, "ver", MOCK_NVS_U16, &usVer, sizeof usVer);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, szRegion);
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 300, "blob of another version is not adopted");
    TCHECK(!mock_nvs_find(PART, NS, "cfg") && !mock_nvs_find(PART, NS, "ver"), "...and erased");
    TCHECK(mock_nvs_count(PART, NS) == 0, "nothing else written");

    /* Right version, wrong size: discarded as well (no partial copy into the image). */
    mock_nvs_reset();
    usVer = DP_CFG_VERSION;
    mock_nvs_put(PART, NS, "ver", MOCK_NVS_U16, &usVer, sizeof usVer);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, szRegion - 1);
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 300 && !mock_nvs_find(PART, NS, "cfg"), "blob one byte short: discarded");
    mock_nvs_reset();
    mock_nvs_put(PART, NS, "ver", MOCK_NVS_U16, &usVer, sizeof usVer);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, 16);
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 300 && DP_REF(Fon_Min_Pressure) == 2.0f, "tiny blob: discarded, image intact");

    /* Half a legacy pair is left alone and does not disturb the per-key load. */
    mock_nvs_reset();
    uint16_t usPort = 8000;
    put_blob("Network_Server_Port", &usPort, 2);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, szRegion);
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 300 && DP_REF(Network_Server_Port) == 8000,
           "blob without a version key is ignored, per-key values load");

    /* Per-key values win over an adopted blob for the same point. */
    mock_nvs_reset();
    usVer = DP_CFG_VERSION;
    mock_nvs_put(PART, NS, "ver", MOCK_NVS_U16, &usVer, sizeof usVer);
    mock_nvs_put(PART, NS, "cfg", MOCK_NVS_BLOB, aucBlob, szRegion);
    reboot();
    TCHECK(w("{\"Fon_Max_On_Time\":555}"), "write after the migration");
    reboot();
    TCHECK(DP_REF(Fon_Max_On_Time) == 555, "later per-key write is what the next boot sees");
}

static void suite_reports(void)
{
    mock_nvs_reset();
    reboot();
    cJSON *o = cJSON_CreateObject();
    int n = dp_report_full(o);
    TCHECK(n == volatile_point_count() && cJSON_GetArraySize(o) == n, "full report: every volatile point (%d)", n);
    TCHECK(!cJSON_GetObjectItem(o, "Fon_Min_Pressure") && !cJSON_GetObjectItem(o, "Device_Serial_Number"),
           "full report carries no config and no identity");
    cJSON_Delete(o);

    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0 && cJSON_GetArraySize(o) == 0, "no changes right after a full report");
    cJSON_Delete(o);

    /* Discrete points: any change, reported once. */
    DP_REF(Fon_Relay_Output) = 1;
    DP_REF(Fon_Current_State) = DP_STATE_ON;
    o = cJSON_CreateObject();
    n = dp_report_changes(o);
    TCHECK(n == 2 && cJSON_IsTrue(cJSON_GetObjectItem(o, "Fon_Relay_Output")) &&
           cJSON_GetObjectItem(o, "Fon_Current_State")->valuedouble == DP_STATE_ON, "BOOL and ENUM changes reported");
    cJSON_Delete(o);
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0, "a change is reported once");
    cJSON_Delete(o);

    /* Analog with deadband 0.05 bar: baseline moves only when reported. */
    DP_REF(Fon_Current_Pressure) = 0.04f;
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0, "0.04 bar change is inside the deadband");
    cJSON_Delete(o);
    DP_REF(Fon_Current_Pressure) = 0.08f;
    o = cJSON_CreateObject();
    n = dp_report_changes(o);
    TCHECK(n == 1 && cJSON_GetObjectItem(o, "Fon_Current_Pressure") != NULL,
           "slow drift adds up against the last REPORTED value (0.08 bar)");
    cJSON_Delete(o);
    DP_REF(Fon_Current_Pressure) = 0.10f;
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0, "0.02 bar from the new baseline: not reported");
    cJSON_Delete(o);
    DP_REF(Fon_Current_Pressure) = 0.02f;
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 1, "falling by 0.06 bar is reported too");
    cJSON_Delete(o);

    /* Analog without a deadband and config points are periodic-only. */
    DP_REF(System_Uptime) = 12345;
    DP_REF(Fon_Run_Time) = 99;
    TCHECK(w("{\"Fon_Max_Starts_Per_Hour\":5}"), "config write");
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0, "counters without deadband and config points never appear as changes");
    cJSON_Delete(o);

    /* A local snapshot must not swallow the cloud session's pending change. */
    DP_REF(Fon_Relay_Output) = 0;
    o = cJSON_CreateObject();
    n = dp_report_full_noreset(o);
    TCHECK(n == volatile_point_count(), "noreset snapshot has the same content size");
    cJSON_Delete(o);
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 1, "change still pending after a noreset snapshot");
    cJSON_Delete(o);
    DP_REF(Fon_Relay_Output) = 1;
    o = cJSON_CreateObject();
    dp_report_full(o);
    cJSON_Delete(o);
    o = cJSON_CreateObject();
    TCHECK(dp_report_changes(o) == 0, "a full report takes the pending change with it");
    cJSON_Delete(o);

    /* dp_refresh fills the heap figures. */
    DP_REF(System_Memory_Free) = 0;
    dp_refresh();
    TCHECK(DP_REF(System_Memory_Free) != 0, "dp_refresh samples the free heap");
}

int main(void)
{
    mock_rtos_reset();
    mock_nvs_reset();
    dp_init(NULL);
    suite_catalog();
    suite_defaults();
    suite_identity();
    suite_write_checks();
    suite_persistence();
    suite_save_failures();
    suite_load_fallbacks();
    suite_legacy_blob();
    suite_reports();
    TCHECK(g_mock_rtos.mutex_deadlocks == 0 && g_mock_rtos.sem_would_block == 0,
           "store mutex never requested while held (%d)", g_mock_rtos.sem_would_block);
    return tcheck_summary("test_datapoints_nvs");
}
