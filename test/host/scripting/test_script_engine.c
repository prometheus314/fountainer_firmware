// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of the Duktape engine (script_engine.c + js_binding.c + vendored
 * duktape.c) on the budgeted arena mock, with the real datapoints.c +
 * cJSON: loading (syntax error, missing tick, init), tick() with dp.get/
 * dp.set (types, RO, unknown, forbidden, range, NVS unchanged),
 * dp.list, log, now, runtime errors, exec timeout, arena exhaustion,
 * error-text sanitising.
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "script_engine.h"
#include "script_arena.h"
#include "scripting.h"
#include "datapoints.h"
#include "logging.h"
#include "nvs.h"
#include "esp_timer.h"
#include "multi_heap.h"

extern int g_log_emit_calls; extern uint16_t g_log_last_ev; extern char g_log_last_txt[];

static char g_err[SCRIPT_ENGINE_ERR_MAX];

/* fresh - new arena + engine, datapoints at defaults. */
static void fresh(void)
{
    nvs_mock_reset();
    dp_identity_t id = { 1, "test", "0.0.0", 0 };
    dp_init(&id);
    g_mock_time_step_us = 0;
    script_engine_destroy();
    TCHECK(script_arena_reset(), "arena reset");
    TCHECK(script_engine_create(g_err, sizeof g_err), "engine create (%s)", g_err);
}

static bool load(const char *src) { return script_engine_load(src, strlen(src), g_err, sizeof g_err); }
static bool tick(void)            { return script_engine_tick(NULL, g_err, sizeof g_err); }

static void suite_load(void)
{
    fresh();
    TCHECK(script_engine_alive(), "alive after create");
    size_t fr0 = 0; script_arena_info(&fr0, NULL, NULL);
    TCHECK(fr0 > 0 && fr0 < SCRIPTING_ARENA_BYTES, "empty heap uses %zu B of the arena", SCRIPTING_ARENA_BYTES - fr0);
    printf("   M2 host: empty Duktape heap = %zu B (arena %u)\n", SCRIPTING_ARENA_BYTES - fr0, SCRIPTING_ARENA_BYTES);

    TCHECK(load("function tick() {}"), "minimal: %s", g_err);
    TCHECK(tick() && tick(), "two ticks");

    TCHECK(!load("var x = 1;"), "rejected without tick()");
    TCHECK(strstr(g_err, "no tick()") != NULL, "error text: %s", g_err);

    TCHECK(!load("var ok = 1;\nfunction tick( {"), "syntax error rejected");
    TCHECK(strncmp(g_err, "SyntaxError", 11) == 0 && strstr(g_err, "line 2"), "SyntaxError with line: %s", g_err);

    TCHECK(!load("throw new Error('top');"), "top-level exception rejected");
    TCHECK(strstr(g_err, "top") != NULL, "text: %s", g_err);

    TCHECK(!load("function init() { throw new TypeError('bad init'); } function tick() {}"), "init() exception rejected");
    TCHECK(strstr(g_err, "bad init") != NULL, "text: %s", g_err);

    /* init() runs exactly once, state persists across ticks. */
    TCHECK(load("var n = 0; function init() { n = 10; } function tick() { n++; if (n < 11) throw new Error('n=' + n); }"),
           "init + state: %s", g_err);
    TCHECK(tick() && tick(), "n counts across ticks");

    script_engine_destroy();
    TCHECK(!script_engine_alive(), "destroy");
    TCHECK(!tick() && !strcmp(g_err, "no_engine"), "tick without engine: no_engine");
    TCHECK(!load("function tick(){}") && !strcmp(g_err, "no_engine"), "load without engine");
}

static void suite_dp(void)
{
    fresh();
    /* Types of dp.get. */
    TCHECK(load("function tick() {"
                " if (typeof dp.get('System_Uptime') !== 'number') throw new Error('u32');"
                " if (typeof dp.get('Fon_Pressure_Manual') !== 'boolean') throw new Error('bool');"
                " if (typeof dp.get('Web_User') !== 'string') throw new Error('str');"
                " if (typeof dp.get('Fon_Current_Pressure') !== 'number') throw new Error('f32');"
                "}"), "load types");
    DP_REF(System_Uptime) = 4711;
    TCHECK(tick(), "dp.get types ok (%s)", g_err);

    TCHECK(load("function tick() { return dp.get('Nope_Nothing'); }") && !tick(), "unknown point throws");
    TCHECK(strstr(g_err, "ReferenceError") && strstr(g_err, "Nope_Nothing"), "text: %s", g_err);

    /* dp.set: F32 volatile. */
    TCHECK(load("function tick() { if (dp.set('Fon_Pressure_Value', 2.5) !== true) throw new Error('ret'); }") && tick(),
           "dp.set F32: %s", g_err);
    TCHECK(DP_REF(Fon_Pressure_Value) > 2.49f && DP_REF(Fon_Pressure_Value) < 2.51f, "value arrived");
    /* BOOL. */
    TCHECK(load("function tick() { dp.set('Fon_Pressure_Manual', true); }") && tick() && DP_REF(Fon_Pressure_Manual) == 1,
           "dp.set BOOL");
    /* Range. */
    TCHECK(load("function tick() { dp.set('Fon_Pressure_Value', 500); }") && !tick(), "out of range throws");
    TCHECK(strstr(g_err, "Fon_Pressure_Value: out_of_range") != NULL, "text: %s", g_err);
    /* RO. */
    TCHECK(load("function tick() { dp.set('System_Uptime', 1); }") && !tick() && strstr(g_err, "read-only"), "RO throws: %s", g_err);
    /* forbidden. */
    TCHECK(load("function tick() { dp.set('Script_Command', 3); }") && !tick() && strstr(g_err, "not scriptable"), "Script_* forbidden: %s", g_err);
    TCHECK(load("function tick() { dp.set('Network_Save', 1); }") && !tick() && strstr(g_err, "not scriptable"), "Network_Save forbidden");
    /* NVS point: first write true, second false (unchanged, no flash). */
    TCHECK(load("var r = []; function tick() { r.push(dp.set('Web_User', 'bob')); if (r.length == 2 && (r[0] !== true || r[1] !== false)) throw new Error('nvs ' + r); }"),
           "load nvs");
    TCHECK(tick() && tick(), "NVS unchanged -> false (%s)", g_err);
    TCHECK(!strcmp(DP_REF(Web_User), "bob"), "STR arrived");
    /* Type mismatch on STR: number is converted to string -> ok. */
    TCHECK(load("function tick() { dp.set('Web_User', 42); }") && tick() && !strcmp(DP_REF(Web_User), "42"), "number -> STR");

    /* dp.list */
    char src[256];
    snprintf(src, sizeof src,
             "function tick() { var l = dp.list(); if (l.length !== %d) throw new Error('len ' + l.length);"
             " if (l.indexOf('Script_State') < 0) throw new Error('missing'); }", (int)DP_COUNT);
    TCHECK(load(src) && tick(), "dp.list() %d names (%s)", (int)DP_COUNT, g_err);

    /* log / now */
    g_mock_time_us = 123456000;
    TCHECK(load("function tick() { log('hello ' + 42); if (now() !== 123456) throw new Error('now ' + now()); }") && tick(),
           "log + now (%s)", g_err);
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_LOG && !strcmp(g_log_last_txt, "hello 42"), "log() as a record");
}

static void suite_faults(void)
{
    fresh();
    TCHECK(load("function tick() {\n  var a = 1;\n  undefinedFn();\n}") && !tick(), "runtime error");
    TCHECK(strstr(g_err, "Error") && strstr(g_err, "(line 3)"), "text with line: %s", g_err);
    TCHECK(script_engine_alive() && load("function tick() {}") && tick(), "engine still usable after an error");

    /* Exec timeout: the clock advances 1 ms on every read. */
    g_mock_time_step_us = 1000;
    TCHECK(load("function tick() { while (true) {} }"), "load loop");
    TCHECK(!tick(), "endless loop aborted");
    TCHECK(strstr(g_err, "RangeError") && strstr(g_err, "timeout"), "timeout text: %s", g_err);
    g_mock_time_step_us = 0;
    TCHECK(load("function tick() {}") && tick(), "still usable after timeout");

    /* Arena exhausted -> RangeError, engine survives. */
    TCHECK(load("function tick() { var a = []; for (;;) a.push('0123456789abcdef' + a.length); }"), "load alloc");
    TCHECK(!tick(), "arena exhaustion aborted");
    TCHECK(strstr(g_err, "RangeError") || strstr(g_err, "alloc"), "text: %s", g_err);
    script_engine_gc();
    size_t fr = 0, mn = 0; script_arena_info(&fr, &mn, NULL);
    TCHECK(fr > SCRIPTING_ARENA_BYTES / 2, "memory free again after GC (%zu B, min %zu)", fr, mn);
    TCHECK(load("function tick() {}") && tick(), "still usable");

    /* Timeout hook directly. */
    g_mock_time_us = 1000000;
    script_engine_deadline_set(900, true);
    TCHECK(script_engine_timeout_check(NULL) == 1, "deadline exceeded -> 1");
    script_engine_deadline_set(2000, true);
    TCHECK(script_engine_timeout_check(NULL) == 0, "before deadline -> 0");
    script_engine_deadline_set(0, false);
    TCHECK(script_engine_timeout_check(NULL) == 0, "disarmed -> 0");

    /* Error-text sanitising. */
    char buf[16];
    script_engine_err_copy(buf, sizeof buf, "a\"b\\c\nd\te0123456789");
    TCHECK(!strcmp(buf, "a b c d e012345"), "sanitising + truncation: '%s'", buf);
    script_engine_err_copy(buf, sizeof buf, NULL);
    TCHECK(!strcmp(buf, "error"), "NULL -> error");
}

static void suite_memory_profile(void)
{
    /* Measurement aid M2/M3 (host numbers are only indicative; the allocator
     * mock counts payload bytes + 16 B header): typical 1 kB script. */
    fresh();
    const char *typical =
        "var last = 0, cnt = 0;\n"
        "function init() { log('init'); }\n"
        "function tick() {\n"
        "  var p = dp.get('Fon_Current_Pressure');\n"
        "  var st = dp.get('Fon_Current_State');\n"
        "  if (p < 1.5 && st === 3 && now() - last > 60000) { last = now(); cnt++; log('low ' + p.toFixed(2) + ' #' + cnt); }\n"
        "  if (cnt > 1000) cnt = 0;\n"
        "}\n";
    size_t f0 = 0; script_arena_info(&f0, NULL, NULL);
    TCHECK(load(typical), "typical script loads: %s", g_err);
    size_t f1 = 0; script_arena_info(&f1, NULL, NULL);
    for (int i = 0; i < 100; i++) TCHECK(tick(), "tick %d (%s)", i, g_err);
    script_engine_gc();
    size_t f2 = 0, mn = 0; script_arena_info(&f2, &mn, NULL);
    printf("   M3 host: script %zu B -> %zu B used after load, %zu B after 100 ticks, min free %zu B\n",
           strlen(typical), f0 - f1, f0 - f2, mn);
    TCHECK(f0 - f2 < 24 * 1024, "100 ticks without a leak (%zu B used)", f0 - f2);
}

int main(void)
{
    suite_load();
    suite_dp();
    suite_faults();
    suite_memory_profile();
    return tcheck_summary("test_script_engine");
}
