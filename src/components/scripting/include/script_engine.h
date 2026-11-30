// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_engine — the ONE Duktape heap of the device (docs/Scripting.md §7).
 *
 * Pure wrapper around the vendored Duktape (duktape/, low-memory + ROM
 * built-ins profile from tools/vendor_duktape.sh): create the heap on the
 * script arena, register the JS API (js_binding.h), compile + run a script,
 * call tick() under an execution timeout, destroy. No FreeRTOS inside — the
 * caller (script_runner.c on target, test_script_engine.c on the host) owns
 * the task; every function here runs on that one task.
 *
 * Error texts are copied into caller buffers, trimmed to fit and stripped of
 * '"', '\\' and control characters so they can go straight into Script_Error
 * and the web UI's JSON.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCRIPT_ENGINE_ERR_MAX 64   /* == DP_STR_MAX (Script_Error) */

/* Create the heap on the arena (script_arena.h). Registers dp/log/now.
 * False (+err) when the arena cannot host even the empty heap. */
bool script_engine_create(char *err, size_t errcap);

/* Compile + run the program (defines the globals), require a callable
 * global tick(), call init() when present. One execution timeout covers the
 * top-level run and init() each. False (+err, e.g. "SyntaxError: parse error
 * (line 3)", "no tick() function", "RangeError: execution timeout"). */
bool script_engine_load(const char *src, size_t len, char *err, size_t errcap);

/* Call tick() once under the execution timeout. elapsed_ms (optional) gets
 * the wall time of the call. False (+err) on any exception; the caller then
 * stops the script (the heap itself is still consistent). */
bool script_engine_tick(uint32_t *elapsed_ms, char *err, size_t errcap);

/* Forced mark-and-sweep (reference cycles); cheap on small heaps. */
void script_engine_gc(void);

/* Destroy the heap (idempotent). The arena content is garbage afterwards. */
void script_engine_destroy(void);

bool script_engine_alive(void);

/* Execution-timeout window for the current call (ms since boot, wraps). The
 * runner never needs these; exposed for tests. */
void script_engine_deadline_set(uint32_t deadline_ms, bool armed);

/* Fatal-error sink (Duktape internal error / unprotected throw; must not
 * return). Target: log + suspend the script task. NULL = abort(). */
void script_engine_fatal_hook_set(void (*cb)(const char *msg));

/* Hooks referenced from duk_config.h (tools/vendor_duktape.sh fixup lines). */
int  script_engine_timeout_check(void *udata);
void script_engine_fatal(void *udata, const char *msg);

/* Copy text into dst (errcap bytes), sanitising for JSON/Script_Error. */
void script_engine_err_copy(char *dst, size_t cap, const char *text);
