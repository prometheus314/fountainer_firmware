// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test der Duktape-Engine (script_engine.c + js_binding.c + vendored
 * duktape.c) auf dem budgetierten Arena-Mock, mit echtem datapoints.c +
 * cJSON: Laden (Syntaxfehler, fehlendes tick, init), tick() mit dp.get/
 * dp.set (Typen, RO, unbekannt, forbidden, Bereich, NVS-unveraendert),
 * dp.list, log, now, Laufzeitfehler, Exec-Timeout, Arena-Erschoepfung,
 * Fehlertext-Sanitisierung.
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

/* fresh — Arena + Engine neu, Datenpunkte auf Defaults. */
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
    TCHECK(script_engine_alive(), "alive nach create");
    size_t fr0 = 0; script_arena_info(&fr0, NULL, NULL);
    TCHECK(fr0 > 0 && fr0 < SCRIPTING_ARENA_BYTES, "leerer Heap belegt %zu B der Arena", SCRIPTING_ARENA_BYTES - fr0);
    printf("   M2 host: leerer Duktape-Heap = %zu B (Arena %u)\n", SCRIPTING_ARENA_BYTES - fr0, SCRIPTING_ARENA_BYTES);

    TCHECK(load("function tick() {}"), "minimal: %s", g_err);
    TCHECK(tick() && tick(), "zwei Ticks");

    TCHECK(!load("var x = 1;"), "ohne tick() abgelehnt");
    TCHECK(strstr(g_err, "no tick()") != NULL, "Fehlertext: %s", g_err);

    TCHECK(!load("var ok = 1;\nfunction tick( {"), "Syntaxfehler abgelehnt");
    TCHECK(strncmp(g_err, "SyntaxError", 11) == 0 && strstr(g_err, "line 2"), "SyntaxError mit Zeile: %s", g_err);

    TCHECK(!load("throw new Error('top');"), "Top-Level-Exception abgelehnt");
    TCHECK(strstr(g_err, "top") != NULL, "Text: %s", g_err);

    TCHECK(!load("function init() { throw new TypeError('bad init'); } function tick() {}"), "init()-Exception abgelehnt");
    TCHECK(strstr(g_err, "bad init") != NULL, "Text: %s", g_err);

    /* init() laeuft genau einmal, Zustand bleibt ueber Ticks erhalten. */
    TCHECK(load("var n = 0; function init() { n = 10; } function tick() { n++; if (n < 11) throw new Error('n=' + n); }"),
           "init + Zustand: %s", g_err);
    TCHECK(tick() && tick(), "n zaehlt ueber Ticks");

    script_engine_destroy();
    TCHECK(!script_engine_alive(), "destroy");
    TCHECK(!tick() && !strcmp(g_err, "no_engine"), "tick ohne Engine: no_engine");
    TCHECK(!load("function tick(){}") && !strcmp(g_err, "no_engine"), "load ohne Engine");
}

static void suite_dp(void)
{
    fresh();
    /* Typen von dp.get. */
    TCHECK(load("function tick() {"
                " if (typeof dp.get('System_Uptime') !== 'number') throw new Error('u32');"
                " if (typeof dp.get('Fon_Pressure_Manual') !== 'boolean') throw new Error('bool');"
                " if (typeof dp.get('Web_User') !== 'string') throw new Error('str');"
                " if (typeof dp.get('Fon_Current_Pressure') !== 'number') throw new Error('f32');"
                "}"), "load typen");
    DP_REF(System_Uptime) = 4711;
    TCHECK(tick(), "dp.get Typen ok (%s)", g_err);

    TCHECK(load("function tick() { return dp.get('Nope_Nothing'); }") && !tick(), "unbekannter Punkt wirft");
    TCHECK(strstr(g_err, "ReferenceError") && strstr(g_err, "Nope_Nothing"), "Text: %s", g_err);

    /* dp.set: F32 volatile. */
    TCHECK(load("function tick() { if (dp.set('Fon_Pressure_Value', 2.5) !== true) throw new Error('ret'); }") && tick(),
           "dp.set F32: %s", g_err);
    TCHECK(DP_REF(Fon_Pressure_Value) > 2.49f && DP_REF(Fon_Pressure_Value) < 2.51f, "Wert angekommen");
    /* BOOL. */
    TCHECK(load("function tick() { dp.set('Fon_Pressure_Manual', true); }") && tick() && DP_REF(Fon_Pressure_Manual) == 1,
           "dp.set BOOL");
    /* Bereich. */
    TCHECK(load("function tick() { dp.set('Fon_Pressure_Value', 500); }") && !tick(), "ausser Bereich wirft");
    TCHECK(strstr(g_err, "Fon_Pressure_Value: out_of_range") != NULL, "Text: %s", g_err);
    /* RO. */
    TCHECK(load("function tick() { dp.set('System_Uptime', 1); }") && !tick() && strstr(g_err, "read-only"), "RO wirft: %s", g_err);
    /* forbidden. */
    TCHECK(load("function tick() { dp.set('Script_Command', 3); }") && !tick() && strstr(g_err, "not scriptable"), "Script_* verboten: %s", g_err);
    TCHECK(load("function tick() { dp.set('Network_Save', 1); }") && !tick() && strstr(g_err, "not scriptable"), "Network_Save verboten");
    /* NVS-Punkt: erster Write true, zweiter false (unveraendert, kein Flash). */
    TCHECK(load("var r = []; function tick() { r.push(dp.set('Web_User', 'bob')); if (r.length == 2 && (r[0] !== true || r[1] !== false)) throw new Error('nvs ' + r); }"),
           "load nvs");
    TCHECK(tick() && tick(), "NVS unveraendert -> false (%s)", g_err);
    TCHECK(!strcmp(DP_REF(Web_User), "bob"), "STR angekommen");
    /* Typfehler bei STR: Zahl wird zu String gewandelt -> ok. */
    TCHECK(load("function tick() { dp.set('Web_User', 42); }") && tick() && !strcmp(DP_REF(Web_User), "42"), "Zahl -> STR");

    /* dp.list */
    char src[256];
    snprintf(src, sizeof src,
             "function tick() { var l = dp.list(); if (l.length !== %d) throw new Error('len ' + l.length);"
             " if (l.indexOf('Script_State') < 0) throw new Error('missing'); }", (int)DP_COUNT);
    TCHECK(load(src) && tick(), "dp.list() %d Namen (%s)", (int)DP_COUNT, g_err);

    /* log / now */
    g_mock_time_us = 123456000;
    TCHECK(load("function tick() { log('hello ' + 42); if (now() !== 123456) throw new Error('now ' + now()); }") && tick(),
           "log + now (%s)", g_err);
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_LOG && !strcmp(g_log_last_txt, "hello 42"), "log() als Record");
}

static void suite_faults(void)
{
    fresh();
    TCHECK(load("function tick() {\n  var a = 1;\n  undefinedFn();\n}") && !tick(), "Laufzeitfehler");
    TCHECK(strstr(g_err, "Error") && strstr(g_err, "(line 3)"), "Text mit Zeile: %s", g_err);
    TCHECK(script_engine_alive() && load("function tick() {}") && tick(), "Engine nach Fehler weiter nutzbar");

    /* Exec-Timeout: Uhr laeuft bei jedem Ablesen 1 ms weiter. */
    g_mock_time_step_us = 1000;
    TCHECK(load("function tick() { while (true) {} }"), "load loop");
    TCHECK(!tick(), "Endlosschleife abgebrochen");
    TCHECK(strstr(g_err, "RangeError") && strstr(g_err, "timeout"), "Timeout-Text: %s", g_err);
    g_mock_time_step_us = 0;
    TCHECK(load("function tick() {}") && tick(), "nach Timeout weiter nutzbar");

    /* Arena erschoepft -> RangeError, Engine ueberlebt. */
    TCHECK(load("function tick() { var a = []; for (;;) a.push('0123456789abcdef' + a.length); }"), "load alloc");
    TCHECK(!tick(), "Arena-Erschoepfung abgebrochen");
    TCHECK(strstr(g_err, "RangeError") || strstr(g_err, "alloc"), "Text: %s", g_err);
    script_engine_gc();
    size_t fr = 0, mn = 0; script_arena_info(&fr, &mn, NULL);
    TCHECK(fr > SCRIPTING_ARENA_BYTES / 2, "Speicher nach GC wieder frei (%zu B, min %zu)", fr, mn);
    TCHECK(load("function tick() {}") && tick(), "weiter nutzbar");

    /* Timeout-Hook direkt. */
    g_mock_time_us = 1000000;
    script_engine_deadline_set(900, true);
    TCHECK(script_engine_timeout_check(NULL) == 1, "Deadline ueberschritten -> 1");
    script_engine_deadline_set(2000, true);
    TCHECK(script_engine_timeout_check(NULL) == 0, "vor Deadline -> 0");
    script_engine_deadline_set(0, false);
    TCHECK(script_engine_timeout_check(NULL) == 0, "unscharf -> 0");

    /* Fehlertext-Sanitisierung. */
    char buf[16];
    script_engine_err_copy(buf, sizeof buf, "a\"b\\c\nd\te0123456789");
    TCHECK(!strcmp(buf, "a b c d e012345"), "Sanitisierung + Kuerzung: '%s'", buf);
    script_engine_err_copy(buf, sizeof buf, NULL);
    TCHECK(!strcmp(buf, "error"), "NULL -> error");
}

static void suite_memory_profile(void)
{
    /* Messhilfe M2/M3 (Host-Zahlen sind nur Richtwerte; der Allocator-Mock
     * zaehlt Nutzbytes + 16 B Header): typisches 1-kB-Script. */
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
    TCHECK(load(typical), "typisches Script laedt: %s", g_err);
    size_t f1 = 0; script_arena_info(&f1, NULL, NULL);
    for (int i = 0; i < 100; i++) TCHECK(tick(), "tick %d (%s)", i, g_err);
    script_engine_gc();
    size_t f2 = 0, mn = 0; script_arena_info(&f2, &mn, NULL);
    printf("   M3 host: Script %zu B -> nach Laden %zu B belegt, nach 100 Ticks %zu B, min frei %zu B\n",
           strlen(typical), f0 - f1, f0 - f2, mn);
    TCHECK(f0 - f2 < 24 * 1024, "100 Ticks ohne Leck (belegt %zu B)", f0 - f2);
}

int main(void)
{
    suite_load();
    suite_dp();
    suite_faults();
    suite_memory_profile();
    return tcheck_summary("test_script_engine");
}
