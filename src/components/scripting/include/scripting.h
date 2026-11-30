// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * scripting — command/state logic behind the Script_* datapoints
 * (docs/Scripting.md). Owns the scripting mutex, mirrors the store into
 * Script_State/_Size/_CRC/_Error, executes Script_Command and drives the
 * JavaScript engine (Duktape, script_engine.h) through script_runner.h:
 * "active" means the script task is running tick() every SCRIPTING_TICK_MS.
 *
 * Callers: task_com_apply_dp_write (Script_Command from cloud/local/CAN),
 * web_ui (buttons + upload), main (autostart, OTA hold), selftest.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "script_store.h"

/* ---- Engine sizing (no Kconfig in this project: compile-time defaults,
 *      overridable via build flags; measured in docs/Scripting_Measurements.md) */
#ifndef SCRIPTING_ARENA_BYTES
#define SCRIPTING_ARENA_BYTES     (32u * 1024u)  /* static Duktape heap (multi_heap): empty heap
                                                   * ~3.5 kB, compile peak ~4x source -> 4 kB
                                                   * script ~20 kB (measured on target)        */
#endif
#ifndef SCRIPTING_TASK_STACK
#define SCRIPTING_TASK_STACK      12288u         /* script task stack, bytes: ~6 kB used at
                                                   * compile (reclimits 60 bound the rest) */
#endif
#ifndef SCRIPTING_TASK_PRIO
#define SCRIPTING_TASK_PRIO       2              /* below every control/telemetry task */
#endif
#ifndef SCRIPTING_TASK_CORE
#define SCRIPTING_TASK_CORE       0              /* core 1 stays with the pump loop   */
#endif
#ifndef SCRIPTING_TICK_MS
#define SCRIPTING_TICK_MS         1000u          /* tick() period                      */
#endif
#ifndef SCRIPTING_EXEC_TIMEOUT_MS
#define SCRIPTING_EXEC_TIMEOUT_MS 200u           /* per call: top level, init(), tick() */
#endif
#ifndef SCRIPTING_LOAD_TIMEOUT_MS
#define SCRIPTING_LOAD_TIMEOUT_MS 5000u          /* task start + compile + init()      */
#endif
#ifndef SCRIPTING_GC_EVERY_TICKS
#define SCRIPTING_GC_EVERY_TICKS  60u            /* forced mark-and-sweep (cycles)     */
#endif

typedef enum {
    SCRIPT_STATE_NONE    = 0,   /* nothing stored */
    SCRIPT_STATE_STORED  = 1,   /* saved, not active */
    SCRIPT_STATE_ACTIVE  = 2,   /* engine running tick() */
    SCRIPT_STATE_ERROR   = 3,   /* load/tick failed, see Script_Error; engine stopped */
    SCRIPT_STATE_STOPPED = 4,   /* was active (store flag may still be set), engine stopped */
} script_state_t;

typedef enum {
    SCRIPT_CMD_SAVE     = 1,    /* persist the staged upload (protocol path) */
    SCRIPT_CMD_ACTIVATE = 2,    /* (re)start the engine on the stored script */
    SCRIPT_CMD_RESET    = 3,    /* stop + erase */
    SCRIPT_CMD_STOP     = 4,    /* stop, keep the script, clear the active flag */
} script_cmd_t;

/* One-time init after dp_init: mutex, store load, datapoint mirror. Does NOT
 * start the engine (scripting_autostart does). Idempotent. */
bool scripting_init(void);

/* Boot hook (main, after the tasks are up): starts the engine when the store
 * says active AND Script_Autostart is set; otherwise an active-marked script
 * rests in STOPPED until someone activates it. */
void scripting_autostart(void);

/* OTA hold (main glue on EVT_OTA_STARTED / release on failure): stops a
 * running engine (state STOPPED, store flag untouched) and refuses
 * SCRIPT_CMD_ACTIVATE with "ota_running" while held. */
void scripting_ota_hold(bool hold);

/* Persist a complete script body (web UI "Speichern"). A running engine is
 * stopped first: the result is always STORED. Errors (err != NULL):
 * "empty", "too_large", "store_failed", "busy". */
bool scripting_save(const char *body, size_t len, const char **err);

/* Stage an upload for SCRIPT_CMD_SAVE (chunked protocol transfer, later).
 * Stage buffer is heap-allocated on demand and freed by save/reset. Errors:
 * "too_large" (above script_store_max_bytes()), "no_mem". */
bool scripting_stage(const char *body, size_t len, const char **err);
/* Same, adopting a heap buffer (freed by save/reset or on failure). */
bool scripting_stage_take(char *heap_body, size_t len, const char **err);

/* Execute a Script_Command value (1..4). Errors: "invalid_command",
 * "no_upload", "no_script", "store_failed", "ota_running", "busy", plus the
 * engine's load error text (e.g. "SyntaxError: parse error (line 3)"). */
bool scripting_command(uint8_t cmd, const char **err);

/* Body of the stored script into dst (NUL-terminated); -1 when none/too small. */
int  scripting_read(char *dst, size_t cap);
/* `len` bytes from offset `off` of the stored body (no NUL); -1 on error. */
int  scripting_read_range(char *dst, size_t off, size_t len);

script_state_t scripting_state_get(void);
