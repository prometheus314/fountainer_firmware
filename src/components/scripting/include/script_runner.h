// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_runner — the FreeRTOS task around script_engine (target only).
 *
 * start() creates the task (SCRIPTING_TASK_STACK, SCRIPTING_TASK_PRIO), which
 * resets the arena, creates the heap, loads the body and reports the result
 * back synchronously (start() blocks up to SCRIPTING_LOAD_TIMEOUT_MS). The
 * task then calls tick() every SCRIPTING_TICK_MS until stop() notifies it or
 * a tick throws; in the latter case it destroys the engine, exits and calls
 * the fault hook with the error text. The task's stack returns to the heap
 * when it exits — an idle device pays only for the static arena.
 *
 * Mirrors Script_Tick_Count/_Tick_Max_Ms/_Mem_Free/_Mem_Min_Free/_Stack_Free
 * after every tick. Host tests replace this file by mocks/script_runner_mock.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t ticks;          /* since start */
    uint16_t tick_max_ms;    /* longest tick */
    uint32_t mem_free;       /* arena free after the last tick */
    uint32_t mem_min_free;   /* arena low-water mark since start */
    uint32_t stack_free;     /* task stack high-water mark (bytes)          */
} script_runner_stats_t;

/* Create the task and load body (caller keeps body valid until return).
 * False + err text when the load failed or timed out; the task is gone. */
bool script_runner_start(const char *body, size_t len, char *err, size_t errcap);

/* Ask the task to stop and wait up to timeout_ms for its exit. True when the
 * task is gone (or none was running). */
bool script_runner_stop(uint32_t timeout_ms);

bool script_runner_running(void);

/* Called from the script task after it stopped itself on a tick error. */
void script_runner_fault_hook_set(void (*cb)(const char *err));

