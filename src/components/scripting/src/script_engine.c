// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_engine — see script_engine.h.
 */
#include "script_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "duktape.h"
#include "esp_timer.h"
#include "js_binding.h"
#include "script_arena.h"
#include "scripting.h"

static duk_context *s_pCtx;
static uint32_t     s_ulDeadlineMs;
static bool         s_bArmed;
static void       (*s_pfnFatal)(const char *msg);

/* now_ms — milliseconds since boot (wraps after 49 days; only differences
 * are used).
 * Called by: deadline handling, js now()
 */
static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* script_engine_err_copy — bounded copy without characters that would break
 * the JSON of the web UI or the protocol ("\"", "\\", control chars -> ' ').
 * Called by: every error path here, script_runner
 */
void script_engine_err_copy(char *dst, size_t cap, const char *text)
{
    if (!dst || cap == 0) return;
    if (!text) text = "error";
    size_t i = 0;
    for (; text[i] && i + 1 < cap; i++) {
        unsigned char c = (unsigned char)text[i];
        dst[i] = (c < 0x20 || c == '"' || c == '\\' || c == 0x7f) ? ' ' : (char)c;
    }
    dst[i] = '\0';
}

/* ---- hooks referenced from duk_config.h ----------------------------------*/

/* script_engine_timeout_check — Duktape's periodic executor interrupt asks
 * whether the current call exceeded its budget. Must stay non-zero until the
 * RangeError reached our duk_safe_call (Duktape keeps asking while
 * unwinding) — disarmed by the caller afterwards.
 * Called by: Duktape executor (every 256k bytecode instructions)
 */
int script_engine_timeout_check(void *udata)
{
    (void)udata;
    if (!s_bArmed) return 0;
    return (int32_t)(now_ms() - s_ulDeadlineMs) > 0;
}

/* script_engine_fatal — Duktape fatal error (internal inconsistency or a
 * throw outside a protected call). Never returns: the hook suspends the
 * script task; without a hook (host) abort() ends the process.
 * Called by: Duktape
 */
void script_engine_fatal(void *udata, const char *msg)
{
    (void)udata;
    if (s_pfnFatal) s_pfnFatal(msg ? msg : "fatal");
    abort();
}

/* script_engine_fatal_hook_set — install the handler script_engine_fatal calls first.
 *
 * The handler must not return (the runner suspends the script task).
 * Called by: script_runner_start (fatal_suspend)
 */
void script_engine_fatal_hook_set(void (*cb)(const char *msg)) { s_pfnFatal = cb; }

/* script_engine_deadline_set — arm or disarm the execution-timeout check.
 *
 * While armed, the Duktape execution-timeout hook aborts the running script
 * code with a RangeError once the uptime passes deadline_ms.
 * Called by: guarded (around every protected call), load_raw (after the compile)
 */
void script_engine_deadline_set(uint32_t deadline_ms, bool armed)
{
    s_ulDeadlineMs = deadline_ms;
    s_bArmed       = armed;
}

/* duk_alloc_cb / duk_realloc_cb / duk_free_cb — allocator glue (duk_size_t vs size_t).
 *
 * Route every Duktape heap allocation into the script arena.
 * Called by: Duktape (registered in script_engine_create)
 * Calls: script_arena_alloc / _realloc / _free
 */
static void *duk_alloc_cb(void *u, duk_size_t n)             { return script_arena_alloc(u, (size_t)n); }
static void *duk_realloc_cb(void *u, void *p, duk_size_t n)  { return script_arena_realloc(u, p, (size_t)n); }
static void  duk_free_cb(void *u, void *p)                   { script_arena_free(u, p); }

/* ---- protected bodies ---------------------------------------------------- */

/* register_raw — install the JS API (may throw on arena exhaustion).
 * Called by: script_engine_create (via duk_safe_call)
 */
static duk_ret_t register_raw(duk_context *ctx, void *udata)
{
    (void)udata;
    js_binding_register(ctx);
    return 0;
}

typedef struct { const char *src; size_t len; } load_arg_t;

/* load_raw — compile the program, run it (defines the globals), require a
 * callable tick(), run init() when present.
 * Called by: script_engine_load (via duk_safe_call)
 */
static duk_ret_t load_raw(duk_context *ctx, void *udata)
{
    const load_arg_t *a = (const load_arg_t *)udata;
    /* A fresh start never inherits entry points from an earlier program
     * (function declarations are non-configurable: overwrite, not delete). */
    duk_push_global_object(ctx);
    duk_push_undefined(ctx);
    duk_put_prop_string(ctx, -2, "tick");
    duk_push_undefined(ctx);
    duk_put_prop_string(ctx, -2, "init");
    duk_pop(ctx);
    /* Filename "script": gives every function a fileName, which is what lets
     * Duktape blame the JS line of a runtime error (pc2line). */
    duk_push_string(ctx, "script");
    /* Compiling is not bytecode execution and may take >200 ms for a 4-kB
     * script on the ESP32: the execution timeout starts AFTER the compile,
     * once for the top-level run and once more for init(). */
    duk_compile_lstring_filename(ctx, 0 /* program */, a->src, (duk_size_t)a->len);
    script_engine_deadline_set(now_ms() + SCRIPTING_EXEC_TIMEOUT_MS, true);
    duk_call(ctx, 0);
    duk_pop(ctx);
    duk_get_global_string(ctx, "tick");
    if (!duk_is_callable(ctx, -1))
        return duk_error(ctx, DUK_ERR_TYPE_ERROR, "no tick() function");
    duk_pop(ctx);
    if (duk_get_global_string(ctx, "init") && duk_is_callable(ctx, -1)) {
        script_engine_deadline_set(now_ms() + SCRIPTING_EXEC_TIMEOUT_MS, true);
        duk_call(ctx, 0);
    }
    duk_pop(ctx);
    return 0;
}

/* tick_raw — call the global tick().
 * Called by: script_engine_tick (via duk_safe_call)
 */
static duk_ret_t tick_raw(duk_context *ctx, void *udata)
{
    (void)udata;
    duk_get_global_string(ctx, "tick");
    duk_call(ctx, 0);
    duk_pop(ctx);
    return 0;
}

/* guarded — run fn in a protected call, with the execution timeout armed
 * from the start (arm) or by fn itself (load: after compiling); on error copy the message
 * ("SyntaxError: parse error (line 3)", "RangeError: execution timeout", …).
 * Called by: script_engine_load, script_engine_tick
 * Calls: duk_safe_call, duk_safe_to_string
 */
static bool guarded(duk_safe_call_function fn, void *arg, bool arm, char *err, size_t errcap)
{
    script_engine_deadline_set(now_ms() + SCRIPTING_EXEC_TIMEOUT_MS, arm);
    duk_int_t rc = duk_safe_call(s_pCtx, fn, arg, 0, 1);
    script_engine_deadline_set(0, false);
    if (rc != DUK_EXEC_SUCCESS) {
        /* "Name: message" plus the line Duktape recorded (compile errors:
         * lexer line; runtime errors: pc2line of the throwing function). */
        duk_int_t line = 0;
        if (duk_is_object(s_pCtx, -1)) {
            duk_get_prop_string(s_pCtx, -1, "lineNumber");
            line = duk_get_int_default(s_pCtx, -1, 0);
            duk_pop(s_pCtx);
        }
        const char *msg = duk_safe_to_string(s_pCtx, -1);
        if (line > 0 && !strstr(msg, "line ")) {
            char buf[SCRIPT_ENGINE_ERR_MAX + 16];
            snprintf(buf, sizeof buf, "%s (line %d)", msg, (int)line);
            script_engine_err_copy(err, errcap, buf);
        } else {
            script_engine_err_copy(err, errcap, msg);
        }
        duk_pop(s_pCtx);
        return false;
    }
    duk_pop(s_pCtx);
    return true;
}

/* ---- public ----------------------------------------------------------------*/

/* script_engine_create — create a fresh Duktape heap in the arena and register the API.
 *
 * Destroys a previous heap first. False with `err` = "no_mem (heap)" or the
 * error raised while registering the bindings; no heap is left behind then.
 * The arena must have been reset by the caller.
 * Called by: task_main (script_runner.c)
 * Calls: script_engine_destroy, duk_create_heap, guarded(register_raw)
 */
bool script_engine_create(char *err, size_t errcap)
{
    script_engine_destroy();
    s_pCtx = duk_create_heap(duk_alloc_cb, duk_realloc_cb, duk_free_cb, NULL, NULL);
    if (!s_pCtx) {
        script_engine_err_copy(err, errcap, "no_mem (heap)");
        return false;
    }
    if (!guarded(register_raw, NULL, true, err, errcap)) {
        script_engine_destroy();
        return false;
    }
    return true;
}

/* script_engine_load — compile the source and run its top-level code.
 *
 * The compile itself runs without the execution timeout (it may take longer
 * than a tick is allowed to); load_raw arms it for the top-level run and
 * for init(). The script must define tick(). False with the compile/runtime
 * error text ("SyntaxError: ... (line N)") or "no_engine".
 * Called by: task_main (script_runner.c)
 * Calls: guarded(load_raw)
 */
bool script_engine_load(const char *src, size_t len, char *err, size_t errcap)
{
    if (!s_pCtx) { script_engine_err_copy(err, errcap, "no_engine"); return false; }
    load_arg_t a = { src, len };
    return guarded(load_raw, &a, false, err, errcap);
}

/* script_engine_tick — call the script's tick() once, under the execution timeout.
 *
 * elapsed_ms (optional) receives the duration of the call. False with the
 * exception text when tick() threw or ran into the timeout; the caller ends
 * the script then.
 * Called by: task_main (script_runner.c), every SCRIPTING_TICK_MS
 * Calls: guarded(tick_raw)
 */
bool script_engine_tick(uint32_t *elapsed_ms, char *err, size_t errcap)
{
    if (!s_pCtx) { script_engine_err_copy(err, errcap, "no_engine"); return false; }
    uint32_t t0 = now_ms();
    bool ok = guarded(tick_raw, NULL, true, err, errcap);
    if (elapsed_ms) *elapsed_ms = now_ms() - t0;
    return ok;
}

/* script_engine_gc — force a mark-and-sweep run (reference cycles are not freed otherwise).
 *
 * Called by: task_main (script_runner.c), every SCRIPTING_GC_EVERY_TICKS ticks
 */
void script_engine_gc(void)
{
    if (s_pCtx) duk_gc(s_pCtx, 0);
}

/* script_engine_destroy — free the Duktape heap (no-op without one) and disarm the timeout.
 *
 * Called by: script_engine_create, task_main (script_runner.c) on exit
 */
void script_engine_destroy(void)
{
    if (s_pCtx) {
        duk_destroy_heap(s_pCtx);
        s_pCtx = NULL;
    }
    s_bArmed = false;
}

/* script_engine_alive — true while a heap exists (between create and destroy). */
bool script_engine_alive(void) { return s_pCtx != NULL; }
