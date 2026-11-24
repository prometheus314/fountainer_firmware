// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * js_binding — see js_binding.h.
 */
#include "js_binding.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "datapoints.h"
#include "esp_timer.h"
#include "logging.h"
#include "script_engine.h"
#include "scripting.h"

#ifndef SCRIPTING_LOG_TO_CONSOLE
#define SCRIPTING_LOG_TO_CONSOLE 1
#endif

/* js_throw — throw an Error of class code with a formatted message. Unlike
 * duk_error() no C file/line is attached, so Duktape blames the JS line of
 * the calling script instead ("...: out_of_range (line 7)").
 * Called by: every rejection below
 */
static duk_ret_t js_throw(duk_context *ctx, duk_errcode_t code, const char *fmt, ...)
{
    char msg[SCRIPT_ENGINE_ERR_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    duk_push_error_object_raw(ctx, code, NULL, 0, "%s", msg);
    return duk_throw(ctx);
}

/* forbidden — points a script must never write: its own control points and
 * the other command points (they are executed by task_com, not by dp_write).
 * Called by: js_dp_set
 */
static bool forbidden(const char *name)
{
    return strncmp(name, "Script_", 7) == 0 ||
           strcmp(name, "Network_Save") == 0 ||
           strcmp(name, "Log_Command") == 0;
}

/* find_or_throw — catalog lookup with a ReferenceError for unknown names.
 * Called by: js_dp_get, js_dp_set
 */
static const dp_desc_t *find_or_throw(duk_context *ctx, const char *name)
{
    const dp_desc_t *d = dp_find(name);
    if (!d) (void)js_throw(ctx, DUK_ERR_REFERENCE_ERROR, "unknown datapoint '%s'", name);
    return d;
}

/* read_number — current value of a numeric point as double (STR -> NAN).
 * Called by: js_dp_get, js_dp_set (unchanged check)
 */
static double read_number(const dp_desc_t *d)
{
    uint8_t raw[8] = { 0 };
    DP_GET(raw, d);
    switch (d->type) {
    case DP_BOOL: case DP_U8: case DP_ENUM: return raw[0];
    case DP_I8:  { int8_t v;   memcpy(&v, raw, 1); return v; }
    case DP_U16: { uint16_t v; memcpy(&v, raw, 2); return v; }
    case DP_I16: { int16_t v;  memcpy(&v, raw, 2); return v; }
    case DP_U32: { uint32_t v; memcpy(&v, raw, 4); return v; }
    case DP_I32: { int32_t v;  memcpy(&v, raw, 4); return v; }
    case DP_U64: { uint64_t v; memcpy(&v, raw, 8); return (double)v; }
    case DP_F32: { float v;    memcpy(&v, raw, 4); return v; }
    default:     return NAN;
    }
}

/* read_string — STR point under the datapoint lock (consistent snapshot).
 * Called by: js_dp_get, js_dp_set
 */
static bool read_string(const dp_desc_t *d, char *dst, size_t cap)
{
    if (!dp_lock(pdMS_TO_TICKS(100))) return false;
    strncpy(dst, (const char *)DP_SLOT(d), cap - 1);
    dst[cap - 1] = '\0';
    dp_unlock();
    return true;
}

/* js_dp_get — dp.get(name) -> bool | number | string.
 * Called by: script
 */
static duk_ret_t js_dp_get(duk_context *ctx)
{
    const char *name = duk_require_string(ctx, 0);
    const dp_desc_t *d = find_or_throw(ctx, name);
    if (d->access == DP_WO)
        return js_throw(ctx, DUK_ERR_TYPE_ERROR, "'%s' is write-only", name);
    if (d->type == DP_STR) {
        char buf[DP_STR_MAX];
        if (!read_string(d, buf, sizeof buf))
            return js_throw(ctx, DUK_ERR_ERROR, "busy");
        duk_push_string(ctx, buf);
    } else if (d->type == DP_BOOL) {
        duk_push_boolean(ctx, read_number(d) != 0.0);
    } else {
        duk_push_number(ctx, read_number(d));
    }
    return 1;
}

/* js_dp_set — dp.set(name, value) -> true (applied) | false (NVS point
 * unchanged, write skipped to spare the flash). Throws on an unknown or
 * forbidden name and on every dp_write_batch rejection ("<name>: <code>").
 * Called by: script
 * Calls: dp_write_batch
 */
static duk_ret_t js_dp_set(duk_context *ctx)
{
    const char *name = duk_require_string(ctx, 0);
    const dp_desc_t *d = find_or_throw(ctx, name);
    if (forbidden(name))
        return js_throw(ctx, DUK_ERR_TYPE_ERROR, "'%s' is not scriptable", name);
    if (d->access == DP_RO)
        return js_throw(ctx, DUK_ERR_TYPE_ERROR, "'%s' is read-only", name);

    /* Persisted points: skip when the value is already there (flash wear). */
    if (d->persist == DP_NVS) {
        bool same;
        if (d->type == DP_STR) {
            char cur[DP_STR_MAX];
            same = read_string(d, cur, sizeof cur) && strcmp(cur, duk_to_string(ctx, 1)) == 0;
        } else if (d->type == DP_BOOL) {
            same = (read_number(d) != 0.0) == (duk_to_boolean(ctx, 1) != 0);
        } else {
            same = read_number(d) == duk_to_number(ctx, 1);
        }
        if (same) { duk_push_false(ctx); return 1; }
    }

    cJSON *batch = cJSON_CreateObject();
    cJSON *errs  = cJSON_CreateObject();
    if (!batch || !errs) {
        cJSON_Delete(batch); cJSON_Delete(errs);
        return js_throw(ctx, DUK_ERR_ERROR, "no_mem");
    }
    if (d->type == DP_STR)       cJSON_AddStringToObject(batch, name, duk_to_string(ctx, 1));
    else if (d->type == DP_BOOL) cJSON_AddBoolToObject(batch, name, duk_to_boolean(ctx, 1));
    else                         cJSON_AddNumberToObject(batch, name, duk_to_number(ctx, 1));

    bool ok = dp_write_batch(batch, errs, NULL);
    char code[32] = "rejected";
    if (!ok) {
        const cJSON *e = errs->child;
        if (e && cJSON_IsString(e) && e->valuestring) {
            strncpy(code, e->valuestring, sizeof code - 1);
            code[sizeof code - 1] = '\0';
        }
    }
    cJSON_Delete(batch);
    cJSON_Delete(errs);
    if (!ok) return js_throw(ctx, DUK_ERR_ERROR, "%s: %s", name, code);
    duk_push_true(ctx);
    return 1;
}

/* js_dp_list — dp.list() -> [names].
 * Called by: script
 */
static duk_ret_t js_dp_list(duk_context *ctx)
{
    duk_idx_t arr = duk_push_array(ctx);
    for (duk_uarridx_t i = 0; i < DP_COUNT; i++) {
        duk_push_string(ctx, g_dp[i].name);
        duk_put_prop_index(ctx, arr, i);
    }
    return 1;
}

/* js_log — log(text): INFO record LOG_EVT_SCRIPT_LOG (text truncated by the
 * ring to its record limit) and, by default, the console.
 * Called by: script
 */
static duk_ret_t js_log(duk_context *ctx)
{
    const char *txt = duk_safe_to_string(ctx, 0);
    LOG_EMIT0(LOG_LEVEL_INFO, LOG_MOD_SCRIPT, LOG_EVT_SCRIPT_LOG, txt);
#if SCRIPTING_LOG_TO_CONSOLE
    printf("[script] %s\n", txt);
#endif
    return 0;
}

/* js_now — now(): ms since boot.
 * Called by: script
 */
static duk_ret_t js_now(duk_context *ctx)
{
    duk_push_uint(ctx, (duk_uint_t)(esp_timer_get_time() / 1000));
    return 1;
}

/* js_binding_register — install the script API on the global object of a new heap.
 *
 * Creates the `dp` object (get / set / list) and the global functions the
 * scripts may call; everything else of the firmware stays unreachable from
 * JavaScript. Runs inside a protected call, so an allocation failure here
 * surfaces as a load error instead of a fatal.
 * Called by: register_raw (script_engine.c) <- script_engine_create
 * Calls: duk_push_c_function / duk_put_prop_string for each js_* binding above
 */
void js_binding_register(duk_context *ctx)
{
    duk_push_global_object(ctx);

    duk_push_object(ctx);                                  /* dp */
    duk_push_c_function(ctx, js_dp_get, 1);
    duk_put_prop_string(ctx, -2, "get");
    duk_push_c_function(ctx, js_dp_set, 2);
    duk_put_prop_string(ctx, -2, "set");
    duk_push_c_function(ctx, js_dp_list, 0);
    duk_put_prop_string(ctx, -2, "list");
    duk_put_prop_string(ctx, -2, "dp");

    duk_push_c_function(ctx, js_log, 1);
    duk_put_prop_string(ctx, -2, "log");
    duk_push_c_function(ctx, js_now, 0);
    duk_put_prop_string(ctx, -2, "now");

    duk_pop(ctx);                                          /* global */
}
