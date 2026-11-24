// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * js_binding — the JavaScript API a user script sees (DOKU/Scripting.md §8):
 *
 *   dp.get(name)         value of a datapoint (bool / number / string)
 *   dp.set(name, value)  write through dp_write_batch (type, bounds, cross
 *                        constraints, pump safety rules apply); true when
 *                        applied, false when an NVS-backed point already held
 *                        the value (no flash write); throws on rejection
 *   dp.list()            array of all datapoint names
 *   log(text)            INFO record LOG_EVT_SCRIPT_LOG (+ console)
 *   now()                milliseconds since boot (uint32, wraps)
 *
 * Script_* points and the command points Network_Save/Log_Command are not
 * writable from a script ("forbidden"). Pure: datapoints.c + cJSON + logging,
 * host-tested in test/host/scripting/test_script_engine.c.
 */
#pragma once

#include "duktape.h"

/* Install the API into the global object of ctx. Must run inside a protected
 * call (may throw on arena exhaustion). */
void js_binding_register(duk_context *ctx);
