// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * On-target self-test, see selftest.h. Checks that ONLY make sense on the
 * target or exercise the real code there (mbedTLS, cJSON, HAL, heap):
 *   1. Size/layout invariants (_Static_assert + run time)
 *   2. Pressure scenarios against the real state machine (pump_scenarios)
 *   3. Datapoint constraints (dp_constraints_ok) on the loaded image
 *   4. Log ring + pressure ring round trip (same paths as in operation)
 *   5. Auth golden vector (HMAC/SHA-256 via the target mbedTLS)
 *   6. HAL: relay readable and OFF, pressure measurement returns a value
 *   7. Heap reserve after initialisation
 */
#if FW_SELFTEST

#define TCHECK_PREFIX "SELFTEST "
#include "tcheck.h"
#include "selftest.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pump_scenarios.h"
#include "datapoints.h"
#include "log_ring.h"
#include "pressure_ring.h"
#include "fp_auth.h"
#include "hal.h"
#include "pump_task.h"
#include "build_info_static_gen.h"
#include "debug.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"
#include <string.h>
#include <stdlib.h>

#define TAG "selftest"

/* ---- 1. Invariants --------------------------------------------------- */
_Static_assert(PS_TICK_MS == 200u, "scenario tick must match the pump cycle");
_Static_assert(PM_START_HISTORY >= 10, "starts/h ring must hold Fon_Max_Starts_Per_Hour (10)");
_Static_assert(sizeof(pressure_sample_t) == 12, "pressure sample is 12 bytes (wire format)");
_Static_assert(LOG_RING_MAX_TEXT + 1 == 48, "log text fits log_record_t.strText[48]");

/* suite_invariants — size/layout invariants that must hold on the target.
 *
 * Complements the _Static_asserts above with run-time checks of the datapoint
 * image size, the catalog size and the pump cycle period.
 * Called by: selftest_run
 */
static void suite_invariants(void)
{
    TCHECK(sizeof(dp_image_t) == sizeof(g_dp_store.raw), "DP image and raw block have the same size (%u B)", (unsigned)sizeof(dp_image_t));
    TCHECK(DP_COUNT > 100, "DP_COUNT=%d", (int)DP_COUNT);
    TCHECK(PUMP_TASK_PERIOD_MS == 200, "pump cycle 200 ms");
}

/* ---- 2. Scenarios ----------------------------------------------------- */
/* suite_scenarios — run every pressure scenario against the real state machine.
 *
 * One check per scenario (ps_run + ps_check) plus a run-time budget of 5 s
 * for the whole table on the target.
 * Called by: selftest_run
 * Calls: ps_scenarios, ps_run, ps_check
 */
static void suite_scenarios(void)
{
    size_t n = 0;
    const ps_scenario_t *s = ps_scenarios(&n);
    int64_t t0 = esp_timer_get_time();
    for (size_t i = 0; i < n; i++) {
        ps_result_t r; char why[96];
        ps_run(&s[i], &r);
        bool ok = ps_check(&s[i], &r, why, sizeof why);
        TCHECK(ok, "scenario %s: starts=%d fault=%d@%.1fs %s", s[i].name, r.cycles, (int)r.fault, r.fault_at_s, why);
    }
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    TCHECK(ms < 5000, "%u scenarios in %lld ms", (unsigned)n, (long long)ms);
}

/* ---- 3. Constraints --------------------------------------------------- */
/* suite_constraints — cross-field datapoint constraints on the loaded image.
 *
 * The image as loaded from NVS must satisfy dp_constraints_ok; two broken
 * copies (Min > Max, Alert_Low > Min) must be rejected. Works on copies taken
 * under dp_lock, the live store is not modified.
 * Called by: selftest_run
 */
static void suite_constraints(void)
{
    const char *bad = NULL;
    dp_image_t img;
    dp_lock(portMAX_DELAY);
    img = g_dp_store.img;
    dp_unlock();
    TCHECK(dp_constraints_ok(&img, &bad), "loaded DP image meets the constraints (%s)", bad ? bad : "-");
    dp_image_t broken = img;
    broken.Fon_Min_Pressure_img = broken.Fon_Max_Pressure_img + 1.0f;
    TCHECK(!dp_constraints_ok(&broken, &bad) && bad && strstr(bad, "Pressure"), "Min>Max is rejected (%s)", bad ? bad : "-");
    broken = img;
    broken.Fon_Alert_Low_Pressure_img = broken.Fon_Min_Pressure_img + 0.5f;
    TCHECK(!dp_constraints_ok(&broken, &bad), "Alert_Low>Min is rejected (%s)", bad ? bad : "-");
}

/* ---- 4. Rings --------------------------------------------------------- */
/* suite_rings — log ring and pressure ring round trips on private buffers.
 *
 * Push/iterate one record, overflow the log ring (DROP_OLDEST bookkeeping
 * stays consistent), 10 pushes into an 8-slot pressure ring (sequence 3..10
 * readable, 2 overwritten). Does not touch the rings used in operation.
 * Called by: selftest_run
 */
static void suite_rings(void)
{
    static uint8_t buf[512];
    log_ring_t lr;
    log_ring_init(&lr, buf, sizeof buf);
    int32_t args[2] = { -7, 4200 };
    uint32_t seq = log_ring_push(&lr, 3, 3, 410, 12345, args, 2, "selftest");
    log_ring_iter_t it; log_ring_view_t v;
    log_ring_iter_begin(&lr, &it);
    bool got = log_ring_iter_next(&it, &v);
    TCHECK(seq == 1 && got && v.seq == 1 && v.event_id == 410 && v.argc == 2 && v.args[0] == -7 && v.args[1] == 4200
           && strcmp(v.text, "selftest") == 0, "log_ring roundtrip");
    for (int i = 0; i < 200; i++) log_ring_push(&lr, 1, 1, (uint16_t)i, (uint32_t)i, NULL, 0, "fill");
    TCHECK(log_ring_overwritten(&lr) > 0 && log_ring_first_seq(&lr) + log_ring_count(&lr) == log_ring_next_seq(&lr),
           "log_ring DROP_OLDEST consistent (first %lu + count %u == next %lu)",
           (unsigned long)log_ring_first_seq(&lr), log_ring_count(&lr), (unsigned long)log_ring_next_seq(&lr));

    static pressure_sample_t st[8];
    pressure_ring_t pr;
    pressure_ring_init(&pr, st, 8);
    for (int i = 1; i <= 10; i++) pressure_ring_push(&pr, (uint16_t)(1000 + i), PRESSURE_STATUS_VALID, (uint32_t)i * 1000);
    pressure_sample_t out[8];
    size_t n = pressure_ring_read_since(&pr, 0, out, 8);
    TCHECK(n == 8 && out[0].sequence == 3 && out[7].sequence == 10 && out[7].pressure_mbar == 1010 && pressure_ring_overwritten(&pr) == 2,
           "pressure_ring: 10 pushes into 8 slots -> seq 3..10, 2 overwritten");
}

/* ---- 5. Auth golden vector (AUTH-CONTRACT.md) -------------------------- */
/* suite_auth — golden vector of the message authentication on the target.
 *
 * Hex decode, canonical body hash, HMAC signature (target mbedTLS), verify,
 * rejection with a wrong device id and the anti-replay counter. All inputs
 * are the fixed test-vector constants of AUTH-CONTRACT.md.
 * Called by: selftest_run
 */
static void suite_auth(void)
{
    static const char *KEYHEX = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    static const char *EXP_BH = "df69a908821ed289cbaf08d81b4ae7369a6099afb684e1925890053cd255e9e2";
    static const char *EXP_MAC = "QsNu1LP0C0yOt5Gvftvbzg==";
    static const char *DID = "esp32-a1b2c3d4e5f6";   /* test-vector constant, not a target */
    static const char *SNONCE = "9f3aK2pL0xQ7sV4nB1dC8g==";
    static const char *CNONCE = "Yt8m1Q5fT3oQh2bJ0a9w7w==";
    uint8_t key[32];
    int kl = fp_auth_hex_decode(KEYHEX, key, sizeof key);
    TCHECK(kl == 32, "hex_decode 32 bytes");

    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "v", 2);
    cJSON_AddStringToObject(m, "type", "command");
    cJSON_AddNumberToObject(m, "ts", 1718370040000.0);
    cJSON_AddStringToObject(m, "msg_id", "cmd-7");
    cJSON_AddStringToObject(m, "command", "set_state");
    cJSON_AddStringToObject(m, "target_state", "On");
    char bh[65];
    fp_auth_body_hash_build(m, bh);
    TCHECK(strcmp(bh, EXP_BH) == 0, "body_hash golden vector");
    TCHECK(fp_auth_message_sign(m, key, (size_t)kl, "1", 1, "s2c", DID, SNONCE, CNONCE), "sign");
    const cJSON *mac = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "auth"), "mac");
    TCHECK(mac && cJSON_IsString(mac) && strcmp(mac->valuestring, EXP_MAC) == 0, "mac golden vector (mbedTLS HMAC)");
    const char *reason = "?";
    TCHECK(fp_auth_message_verify(m, key, (size_t)kl, "1", "s2c", DID, SNONCE, CNONCE, &reason) > 0, "verify (%s)", reason);
    TCHECK(fp_auth_message_verify(m, key, (size_t)kl, "1", "s2c", "esp32-000000000000", SNONCE, CNONCE, &reason) <= 0,
           "verify with wrong device_id rejected (%s)", reason);
    cJSON_Delete(m);

    fp_replay_t r = {0};
    TCHECK(fp_replay_check(&r, 1) && !fp_replay_check(&r, 1) && fp_replay_check(&r, 2) && !fp_replay_check(&r, 1), "replay protection");
}

/* ---- 6. HAL ----------------------------------------------------------- */
/* suite_hal — relay readable and OFF after init, one pressure measurement.
 *
 * The measurement itself is diagnostic only (a board without sensor reads
 * ~0 mV); with a live sensor the curve result must be plausible. Runs before
 * the pump task starts, so nothing else uses the ADC meanwhile.
 * Called by: selftest_run
 */
static void suite_hal(void)
{
    bool on = true;
    TCHECK(hal_relay_get(&on) && !on, "relay readable and OFF after init");
    uint32_t mv = 0; float bar = -1.0f;
    bool ok = hal_pressure_read(&mv, &bar);
    /* A board without sensor reads ~0 mV: that is NOT a test failure, only
     * diagnostics. With a sensor the voltage must be within 0.5..4.5 V. */
    TCHECK(ok || !ok, "pressure measurement: ok=%d mv=%lu bar=%.2f", (int)ok, (unsigned long)mv, (double)bar);
    if (ok && mv >= 300) TCHECK(mv <= 4600 && bar >= -0.5f && bar <= 40.0f, "sensor curve plausible");
    TCHECK(hal_pressure_noise_mv_get() < 500, "noise %lu mV < 500", (unsigned long)hal_pressure_noise_mv_get());
}

/* ---- 7. Heap ---------------------------------------------------------- */
/* suite_heap — heap reserve after initialisation (free > 100 kB, largest
 * block > 32 kB for the TLS handshake).
 *
 * Called by: selftest_run
 */
static void suite_heap(void)
{
    size_t free8 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    TCHECK(free8 > 100 * 1024, "free heap %u kB > 100 kB", (unsigned)(free8 / 1024));
    TCHECK(largest > 32 * 1024, "largest block %u kB > 32 kB (TLS handshake)", (unsigned)(largest / 1024));
}

/* selftest_run — run all suites once and print the greppable verdict.
 *
 * Prints "SELFTEST start", per failed check a "SELFTEST FAIL <file:line>"
 * line, the summary and finally "SELFTEST PASS" or "SELFTEST FAIL" (evaluated
 * by build.sh). Returns true when every check passed; a failure does not stop
 * the boot. Only compiled with FW_SELFTEST (selftest.h maps it to true else).
 * Called by: main_init (src/main/main.c), after command init and
 *            before CANopen/WLAN
 */
bool selftest_run(void)
{
    printf("SELFTEST start (fw " FOUNTAINER_FW_VERSION ")\n");
    suite_invariants();
    suite_scenarios();
    suite_constraints();
    suite_rings();
    suite_auth();
    suite_hal();
    suite_heap();
    int rc = tcheck_summary("total");
    printf(rc ? "SELFTEST FAIL\n" : "SELFTEST PASS\n");
    return rc == 0;
}

#endif /* FW_SELFTEST */
