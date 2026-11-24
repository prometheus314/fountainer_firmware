// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_arena — see script_arena.h.
 */
#include "script_arena.h"

#include <stdint.h>

#include "multi_heap.h"
#include "scripting.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE s_stLock = portMUX_INITIALIZER_UNLOCKED;
#endif

static uint8_t             s_aucArena[SCRIPTING_ARENA_BYTES] __attribute__((aligned(8)));
static multi_heap_handle_t s_hHeap;

/* script_arena_reset — hand the static block to multi_heap (again).
 *
 * multi_heap_register() re-initialises the TLSF control structure inside the
 * region, so a previous run's fragmentation is gone. The lock lets the
 * monitor read statistics while the script task allocates.
 * Called by: script_runner task (before script_engine_create)
 * Calls: multi_heap_register, multi_heap_set_lock
 */
bool script_arena_reset(void)
{
    s_hHeap = multi_heap_register(s_aucArena, sizeof s_aucArena);
    if (!s_hHeap) return false;
#ifdef ESP_PLATFORM
    multi_heap_set_lock(s_hHeap, &s_stLock);
#endif
    return true;
}

/* script_arena_alloc — allocate from the script arena; NULL when exhausted or not reset yet.
 *
 * `udata` is the Duktape heap user pointer (unused). An exhausted arena makes
 * the engine throw a catchable error; the firmware heap is never touched.
 * Called by: duk_alloc_cb (script_engine.c)
 * Calls: multi_heap_malloc
 */
void *script_arena_alloc(void *udata, size_t size)
{
    (void)udata;
    return s_hHeap ? multi_heap_malloc(s_hHeap, size) : NULL;
}

/* script_arena_realloc — resize a block inside the arena (malloc/free semantics for NULL/0).
 *
 * Called by: duk_realloc_cb (script_engine.c)
 * Calls: multi_heap_realloc
 */
void *script_arena_realloc(void *udata, void *ptr, size_t size)
{
    (void)udata;
    return s_hHeap ? multi_heap_realloc(s_hHeap, ptr, size) : NULL;
}

/* script_arena_free — return a block to the arena; NULL is ignored.
 *
 * Called by: duk_free_cb (script_engine.c)
 * Calls: multi_heap_free
 */
void script_arena_free(void *udata, void *ptr)
{
    (void)udata;
    if (s_hHeap && ptr) multi_heap_free(s_hHeap, ptr);
}

/* script_arena_info — arena statistics: free bytes, low-water mark, largest free block.
 *
 * Every output pointer is optional; all values are 0 before the first
 * script_arena_reset. Safe while the script task allocates (arena lock).
 * Called by: mirror_stats (script_runner.c) -> Script_* datapoints, engine log record
 * Calls: multi_heap_get_info
 */
void script_arena_info(size_t *free_bytes, size_t *min_free, size_t *largest_free)
{
    multi_heap_info_t st = { 0 };
    if (s_hHeap) multi_heap_get_info(s_hHeap, &st);
    if (free_bytes)   *free_bytes   = st.total_free_bytes;
    if (min_free)     *min_free     = st.minimum_free_bytes;
    if (largest_free) *largest_free = st.largest_free_block;
}

