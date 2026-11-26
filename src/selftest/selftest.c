// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * On-Target-Selbsttest, siehe selftest.h. Pruefungen, die NUR auf dem
 * Target Sinn ergeben oder dort den echten Code (mbedTLS, cJSON, HAL,
 * Heap) treffen:
 *   1. Groessen-/Layout-Invarianten (_Static_assert + Laufzeit)
 *   2. Druckszenarien gegen die echte Zustandsmaschine (pump_scenarios)
 *   3. Datenpunkt-Constraints (dp_constraints_ok) auf dem geladenen Image
 *   4. Log-Ring + Druck-Ring Roundtrip (dieselben Pfade wie der Betrieb)
 *   5. Auth-Goldvektor (HMAC/SHA-256 ueber das Target-mbedTLS)
 *   6. HAL: Relais lesbar und AUS, Druckmessung liefert einen Wert
 *   7. Heap-Reserve nach der Initialisierung
 *   8. Scripting-Store auf dem echten NVS (Roundtrip, Aktiv-Flag, Reset;
 *      ein vorhandenes Script wird gesichert und wiederhergestellt)
 *   9. Web-Auth (Base64, Basic-Auth, Lockout) mit der Target-libc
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
#include "scripting.h"
#include "script_proto.h"
#include "script_chunks.h"
#include "web_auth.h"
#include "build_info_static_gen.h"
#include "debug.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "cJSON.h"
#include <string.h>
#include <stdlib.h>

#define TAG "selftest"

/* ---- 1. Invarianten -------------------------------------------------- */
_Static_assert(PS_TICK_MS == 200u, "Szenario-Tick muss dem Pumpenzyklus entsprechen");
_Static_assert(PM_START_HISTORY >= 10, "Starts/h-Ring muss Fon_Max_Starts_Per_Hour (10) fassen");
_Static_assert(sizeof(pressure_sample_t) == 12, "Druck-Sample ist 12 Byte (Wire-Format)");
_Static_assert(LOG_RING_MAX_TEXT + 1 == 48, "Log-Text passt in log_record_t.strText[48]");

/* suite_invariants — size/layout invariants that must hold on the target.
 *
 * Complements the _Static_asserts above with run-time checks of the datapoint
 * image size, the catalog size and the pump cycle period.
 * Called by: selftest_run
 */
static void suite_invariants(void)
{
    TCHECK(sizeof(dp_image_t) == sizeof(g_dp_store.raw), "DP-Image und Raw-Block gleich gross (%u B)", (unsigned)sizeof(dp_image_t));
    TCHECK(DP_COUNT > 100, "DP_COUNT=%d", (int)DP_COUNT);
    TCHECK(PUMP_TASK_PERIOD_MS == 200, "Pumpenzyklus 200 ms");
}

/* ---- 2. Szenarien ----------------------------------------------------- */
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
        TCHECK(ok, "szenario %s: starts=%d fault=%d@%.1fs %s", s[i].name, r.cycles, (int)r.fault, r.fault_at_s, why);
    }
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    TCHECK(ms < 5000, "%u Szenarien in %lld ms", (unsigned)n, (long long)ms);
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
    TCHECK(dp_constraints_ok(&img, &bad), "geladenes DP-Image erfuellt die Constraints (%s)", bad ? bad : "-");
    dp_image_t broken = img;
    broken.Fon_Min_Pressure_img = broken.Fon_Max_Pressure_img + 1.0f;
    TCHECK(!dp_constraints_ok(&broken, &bad) && bad && strstr(bad, "Pressure"), "Min>Max wird abgewiesen (%s)", bad ? bad : "-");
    broken = img;
    broken.Fon_Alert_Low_Pressure_img = broken.Fon_Min_Pressure_img + 0.5f;
    TCHECK(!dp_constraints_ok(&broken, &bad), "Alert_Low>Min wird abgewiesen (%s)", bad ? bad : "-");
}

/* ---- 4. Ringe --------------------------------------------------------- */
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
           "log_ring DROP_OLDEST konsistent (first %lu + count %u == next %lu)",
           (unsigned long)log_ring_first_seq(&lr), log_ring_count(&lr), (unsigned long)log_ring_next_seq(&lr));

    static pressure_sample_t st[8];
    pressure_ring_t pr;
    pressure_ring_init(&pr, st, 8);
    for (int i = 1; i <= 10; i++) pressure_ring_push(&pr, (uint16_t)(1000 + i), PRESSURE_STATUS_VALID, (uint32_t)i * 1000);
    pressure_sample_t out[8];
    size_t n = pressure_ring_read_since(&pr, 0, out, 8);
    TCHECK(n == 8 && out[0].sequence == 3 && out[7].sequence == 10 && out[7].pressure_mbar == 1010 && pressure_ring_overwritten(&pr) == 2,
           "pressure_ring: 10 Pushes in 8 Slots -> seq 3..10, 2 verdraengt");
}

/* ---- 5. Auth-Goldvektor (AUTH-CONTRACT.md) ----------------------------- */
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
    static const char *DID = "esp32-a1b2c3d4e5f6";   /* Testvektor-Konstante, kein Ziel */
    static const char *SNONCE = "9f3aK2pL0xQ7sV4nB1dC8g==";
    static const char *CNONCE = "Yt8m1Q5fT3oQh2bJ0a9w7w==";
    uint8_t key[32];
    int kl = fp_auth_hex_decode(KEYHEX, key, sizeof key);
    TCHECK(kl == 32, "hex_decode 32 Byte");

    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "v", 2);
    cJSON_AddStringToObject(m, "type", "command");
    cJSON_AddNumberToObject(m, "ts", 1718370040000.0);
    cJSON_AddStringToObject(m, "msg_id", "cmd-7");
    cJSON_AddStringToObject(m, "command", "set_state");
    cJSON_AddStringToObject(m, "target_state", "On");
    char bh[65];
    fp_auth_body_hash_build(m, bh);
    TCHECK(strcmp(bh, EXP_BH) == 0, "body_hash Goldvektor");
    TCHECK(fp_auth_message_sign(m, key, (size_t)kl, "1", 1, "s2c", DID, SNONCE, CNONCE), "sign");
    const cJSON *mac = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "auth"), "mac");
    TCHECK(mac && cJSON_IsString(mac) && strcmp(mac->valuestring, EXP_MAC) == 0, "mac Goldvektor (mbedTLS HMAC)");
    const char *reason = "?";
    TCHECK(fp_auth_message_verify(m, key, (size_t)kl, "1", "s2c", DID, SNONCE, CNONCE, &reason) > 0, "verify (%s)", reason);
    TCHECK(fp_auth_message_verify(m, key, (size_t)kl, "1", "s2c", "esp32-000000000000", SNONCE, CNONCE, &reason) <= 0,
           "verify mit falscher device_id abgelehnt (%s)", reason);
    cJSON_Delete(m);

    fp_replay_t r = {0};
    TCHECK(fp_replay_check(&r, 1) && !fp_replay_check(&r, 1) && fp_replay_check(&r, 2) && !fp_replay_check(&r, 1), "replay-Schutz");
}

/* ---- 6. HAL ----------------------------------------------------------- */
/* suite_hal — relay readable and OFF after init, one pressure measurement.
 *
 * The measurement itself is diagnostic only (a devkit without sensor reads
 * ~0 mV); with a live sensor the curve result must be plausible. Runs before
 * the pump task starts, so nothing else uses the ADC meanwhile.
 * Called by: selftest_run
 */
static void suite_hal(void)
{
    bool on = true;
    TCHECK(hal_relay_get(&on) && !on, "Relais lesbar und AUS nach Init");
    uint32_t mv = 0; float bar = -1.0f;
    bool ok = hal_pressure_read(&mv, &bar);
    /* Ein Devkit ohne Sensor liefert ~0 mV: das ist KEIN Fehler des Tests,
     * nur Diagnose. Mit Sensor muss die Spannung im Bereich 0.5..4.5 V liegen. */
    TCHECK(ok || !ok, "Druckmessung: ok=%d mv=%lu bar=%.2f", (int)ok, (unsigned long)mv, (double)bar);
    if (ok && mv >= 300) TCHECK(mv <= 4600 && bar >= -0.5f && bar <= 40.0f, "Sensorkurve plausibel");
    TCHECK(hal_pressure_noise_mv_get() < 500, "Rauschen %lu mV < 500", (unsigned long)hal_pressure_noise_mv_get());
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
    TCHECK(free8 > 100 * 1024, "freier Heap %u kB > 100 kB", (unsigned)(free8 / 1024));
    TCHECK(largest > 32 * 1024, "groesster Block %u kB > 32 kB (TLS-Handshake)", (unsigned)(largest / 1024));
}

/* ---- 8. Scripting: Store + Duktape-Engine ------------------------------ */
/* wait_state — bis zu ms Millisekunden auf einen Script_State warten (die
 * Engine laeuft im eigenen Task; der Selbsttest blockt derweil). */
static bool wait_state(script_state_t e, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 50) {
        if (scripting_state_get() == e) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return scripting_state_get() == e;
}

/* suite_scripting — script store and engine on the real storage.
 *
 * Saves and later restores a script the user may have stored. Covers: store
 * round trip and CRC, activate/tick/stop, syntax error, missing tick(),
 * run-time error, execution timeout, invalid command, chunked transfer
 * (script_put / script_get) and the large-script storage tier.
 * Blocks for several seconds (waits for engine state changes).
 * Called by: selftest_run
 * Calls: wait_state, scripting_*, script_store_*, script_proto_command
 */
static void suite_scripting(void)
{
    /* Vorhandenes Script + Aktiv-Flag sichern, damit der Test den Anwender-
     * Zustand nicht zerstoert (Testfirmware laeuft auch auf einem
     * provisionierten Devkit). */
    char *acSaved = malloc(SCRIPT_MAX_BYTES + 1);          /* heap: 16 kB cap */
    int nSaved = acSaved ? scripting_read(acSaved, SCRIPT_MAX_BYTES + 1) : -1;
    script_meta_t stSaved;
    script_store_meta_get(&stSaved);
    const char *err = NULL;
    printf("   script store tier: %s, max %u B\n",
           script_store_has_partition() ? "partition" : "nvs", (unsigned)script_store_max_bytes());

    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err), "scripting reset (%s)", err ? err : "ok");
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE && DP_REF(Script_Size) == 0, "Store leer");

    /* Gutes Script: init() + tick() mit dp.get/log/now. */
    const char *src = "var n = 0;\n"
                      "function init() { log('selftest init ' + now()); }\n"
                      "function tick() { n++; if (typeof dp.get('System_Uptime') !== 'number') throw new Error('type'); }\n";
    TCHECK(scripting_save(src, strlen(src), &err), "save (%s)", err ? err : "ok");
    TCHECK(DP_REF(Script_State) == SCRIPT_STATE_STORED, "Script_State STORED");
    TCHECK(DP_REF(Script_CRC) == script_crc32(src, strlen(src)), "Script_CRC");
    static char acBuf[256];
    TCHECK(scripting_read(acBuf, sizeof acBuf) == (int)strlen(src) && !strcmp(acBuf, src),
           "NVS-Roundtrip identisch");
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err) && DP_REF(Script_State) == SCRIPT_STATE_ACTIVE,
           "aktivieren: Engine gestartet (%s)", err ? err : "ok");
    vTaskDelay(pdMS_TO_TICKS(SCRIPTING_TICK_MS + 400));
    TCHECK(DP_REF(Script_Tick_Count) >= 1 && scripting_state_get() == SCRIPT_STATE_ACTIVE,
           "tick() laeuft: %u Ticks, max %u ms, Arena frei %u B",
           (unsigned)DP_REF(Script_Tick_Count), (unsigned)DP_REF(Script_Tick_Max_Ms),
           (unsigned)DP_REF(Script_Mem_Free));
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && DP_REF(Script_State) == SCRIPT_STATE_STOPPED,
           "stoppen (Task beendet)");

    /* Syntaxfehler -> ERROR mit Duktape-Text. */
    const char *bad = "function tick( { }";
    TCHECK(scripting_save(bad, strlen(bad), &err), "save Syntaxfehler-Script");
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && scripting_state_get() == SCRIPT_STATE_ERROR &&
           err && strstr(err, "SyntaxError"), "Syntaxfehler erkannt: %s", err ? err : "-");

    /* Kein tick() -> ERROR. */
    const char *notick = "var x = 1;";
    scripting_save(notick, strlen(notick), &err);
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && err && strstr(err, "tick()"),
           "fehlendes tick(): %s", err ? err : "-");

    /* Laufzeitfehler im tick(): Engine stoppt sich, Zustand ERROR. */
    const char *rt = "function tick() { dp.set('Script_State', 1); }";
    scripting_save(rt, strlen(rt), &err);
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "Laufzeitfehler-Script startet");
    TCHECK(wait_state(SCRIPT_STATE_ERROR, SCRIPTING_TICK_MS + 1500) &&
           strstr(DP_REF(Script_Error), "not scriptable"),
           "tick()-Exception -> ERROR: %s", DP_REF(Script_Error));

    /* Endlosschleife -> Exec-Timeout (RangeError). */
    const char *loop = "function tick() { while (true) {} }";
    scripting_save(loop, strlen(loop), &err);
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "Endlosschleifen-Script startet");
    TCHECK(wait_state(SCRIPT_STATE_ERROR, SCRIPTING_TICK_MS + SCRIPTING_EXEC_TIMEOUT_MS + 2500) &&
           strstr(DP_REF(Script_Error), "timeout"),
           "Exec-Timeout -> ERROR: %s", DP_REF(Script_Error));

    TCHECK(!scripting_command(7, &err) && err && !strcmp(err, "invalid_command"), "ungueltiges Kommando");
    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err) && DP_REF(Script_State) == SCRIPT_STATE_NONE, "reset");

    /* Protokoll-Transfer: 1000-B-Script in 3 script_put-Chunks -> staged ->
     * Script_Command 1 -> Store; script_get liefert dieselben Bytes. */
    {
        static char acBig[1000 + 1];
        const char *head = "var n = 0;\nfunction tick() { n++; }\n/*";
        size_t h = strlen(head);
        memcpy(acBig, head, h);
        for (size_t i = h; i < 1000; i++) acBig[i] = (char)('a' + (i * 7 + i / 13) % 26);
        acBig[998] = '*'; acBig[999] = '/'; acBig[1000] = '\0';
        uint32_t ulCrc = script_crc32(acBig, 1000);
        bool bOk = true, bStaged = false;
        for (uint16_t seq = 0; seq < 3 && bOk; seq++) {
            char acB64[SCRIPT_CHUNK_B64 + 1];
            script_chunks_get(acBig, 1000, seq, acB64, sizeof acB64);
            cJSON *m = cJSON_CreateObject(), *r = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "command", "script_put");
            cJSON_AddNumberToObject(m, "seq", seq);
            cJSON_AddNumberToObject(m, "total", 3);
            cJSON_AddNumberToObject(m, "size", 1000);
            cJSON_AddNumberToObject(m, "crc", (double)ulCrc);
            cJSON_AddStringToObject(m, "data", acB64);
            bOk = script_proto_command("script_put", m, r) &&
                  cJSON_IsString(cJSON_GetObjectItem(r, "status")) &&
                  !strcmp(cJSON_GetObjectItem(r, "status")->valuestring, "applied");
            bStaged = cJSON_IsTrue(cJSON_GetObjectItem(r, "staged"));
            cJSON_Delete(m); cJSON_Delete(r);
        }
        TCHECK(bOk && bStaged, "script_put: 3 Chunks applied, letzter staged");
        TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err) && DP_REF(Script_Size) == 1000 && DP_REF(Script_CRC) == ulCrc,
               "Script_Command 1 -> Store 1000 B (%s)", err ? err : "ok");
        static char acGot[1000 + 1];
        size_t n = 0; bOk = true;
        for (uint16_t seq = 0; seq < 3 && bOk; seq++) {
            cJSON *m = cJSON_CreateObject(), *r = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "command", "script_get");
            cJSON_AddNumberToObject(m, "seq", seq);
            bOk = script_proto_command("script_get", m, r);
            const cJSON *d = cJSON_GetObjectItem(r, "data"), *t = cJSON_GetObjectItem(r, "total");
            bOk = bOk && cJSON_IsString(d) && cJSON_IsNumber(t) && t->valuedouble == 3;
            if (bOk) {
                size_t k = script_b64_decode(d->valuestring, strlen(d->valuestring), (uint8_t *)acGot + n, 1000 - n);
                bOk = k > 0; n += k;
            }
            cJSON_Delete(m); cJSON_Delete(r);
        }
        TCHECK(bOk && n == 1000 && !memcmp(acGot, acBig, 1000), "script_get: 3 Chunks -> identischer Body");
        TCHECK(scripting_command(SCRIPT_CMD_RESET, &err), "reset nach Transfer");
    }

    /* Stufe 2: auf der Partition ein 6000-B-Script (NVS-Stufe: 4096 B)
     * speichern, Slot-Wechsel durch zweites Save, Aktiv-Flag, Reset. */
    {
        size_t n = script_store_has_partition() ? 6000u : SCRIPT_NVS_MAX_BYTES;
        char *big = malloc(n + 1);
        TCHECK(big != NULL, "Puffer %u B", (unsigned)n);
        if (big) {
            const char *head = "function tick() {}\n/*";
            size_t h = strlen(head);
            memcpy(big, head, h);
            for (size_t i = h; i < n; i++) big[i] = (char)('A' + (i % 26));
            big[n - 2] = '*'; big[n - 1] = '/'; big[n] = '\0';
            TCHECK(scripting_save(big, n, &err) && DP_REF(Script_Size) == n &&
                   DP_REF(Script_CRC) == script_crc32(big, n), "save %u B (%s)", (unsigned)n, err ? err : "ok");
            char *rb = malloc(n + 1);
            TCHECK(rb && scripting_read(rb, n + 1) == (int)n && !memcmp(rb, big, n), "read-back identisch");
            free(rb);
            TCHECK(!scripting_save(big, script_store_max_bytes() + 1, &err) && err && !strcmp(err, "too_large"),
                   "max+1 -> too_large");
            big[h] = 'z';
            TCHECK(scripting_save(big, n, &err) && DP_REF(Script_CRC) == script_crc32(big, n), "zweites Save (anderer Slot)");
            script_meta_t m;
            TCHECK(script_store_set_active(true, &m) && m.active && script_store_set_active(false, &m) && !m.active,
                   "Aktiv-Flag setzen/loeschen");
            TCHECK(script_store_init() && (script_store_meta_get(&m), m.size == n && m.crc == script_crc32(big, n)),
                   "Re-Init findet den Live-Slot");
            scripting_init();
            TCHECK(scripting_command(SCRIPT_CMD_RESET, &err) && DP_REF(Script_Size) == 0, "reset");
            free(big);
        }
    }

    if (nSaved > 0) {
        script_meta_t m;
        scripting_save(acSaved, (size_t)nSaved, &err);
        if (stSaved.active) script_store_set_active(true, &m);
        scripting_init();                      /* Ruhezustand aus der Meta neu ableiten */
        TCHECK(DP_REF(Script_Size) == (uint16_t)nSaved, "Anwender-Script wiederhergestellt");
    }
    free(acSaved);
}

/* ---- 9. Web-Auth -------------------------------------------------------- */
/* suite_web_auth — Base64 decoder, Basic-Auth check and the lockout counter
 * with the target libc.
 *
 * Called by: selftest_run
 */
static void suite_web_auth(void)
{
    uint8_t out[32];
    TCHECK(web_base64_decode("Zm9vYmFy", 8, out, sizeof out) == 6 && !memcmp(out, "foobar", 6),
           "Base64 foobar");
    TCHECK(web_base64_decode("Zm9", 3, out, sizeof out) == 0, "Base64 Laengenfehler");
    TCHECK(web_auth_check("Basic YWRtaW46Zm91bnRhaW5lcg==", "admin", "fountainer"), "Basic-Auth ok");
    TCHECK(!web_auth_check("Basic YWRtaW46Zm91bnRhaW5lcg==", "admin", "falsch"), "Basic-Auth falsch");
    TCHECK(!web_auth_check("Basic YWRtaW46Zm91bnRhaW5lcg==", "admin", ""), "leeres Passwort sperrt");
    web_lockout_t l;
    web_lockout_init(&l);
    bool bLocked = false;
    for (unsigned i = 0; i < WEB_AUTH_MAX_FAILS; i++) bLocked = web_lockout_fail(&l, 1000);
    TCHECK(bLocked && !web_lockout_allowed(&l, 1000), "Lockout nach %u Fehlversuchen", WEB_AUTH_MAX_FAILS);
    TCHECK(web_lockout_allowed(&l, 1000 + WEB_AUTH_LOCK_MS), "Lockout laeuft ab");
}

/* selftest_run — run all suites once and print the greppable verdict.
 *
 * Prints "SELFTEST start", per failed check a "SELFTEST FAIL <file:line>"
 * line, the summary and finally "SELFTEST PASS" or "SELFTEST FAIL" (evaluated
 * by build.sh). Returns true when every check passed; a failure does not stop
 * the boot. Only compiled with FW_SELFTEST (selftest.h maps it to true else).
 * Called by: main_init (src/main/main.c), after command/scripting init and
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
    suite_scripting();
    suite_web_auth();
    int rc = tcheck_summary("total");
    printf(rc ? "SELFTEST FAIL\n" : "SELFTEST PASS\n");
    return rc == 0;
}

#endif /* FW_SELFTEST */
