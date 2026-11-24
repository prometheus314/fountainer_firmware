// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_arena — the static memory the Duktape heap lives in.
 *
 * SCRIPTING_ARENA_BYTES of .bss handed to ESP-IDF's multi_heap allocator
 * (TLSF, the same code behind malloc) at every engine start, so a script's
 * memory use is deterministic and bounded: when the arena is exhausted the
 * script gets a RangeError, the rest of the system keeps its heap. Reset
 * re-registers the region, i.e. wipes fragmentation between runs.
 *
 * Host tests: mocks/multi_heap.h provides a budgeted malloc-based stand-in.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* (Re)initialise the allocator over the arena. False when multi_heap
 * refuses the region (never on a sane build). */
bool  script_arena_reset(void);

/* Duktape allocator triplet (udata unused). */
void *script_arena_alloc(void *udata, size_t size);
void *script_arena_realloc(void *udata, void *ptr, size_t size);
void  script_arena_free(void *udata, void *ptr);

/* Statistics since the last reset (bytes); any pointer may be NULL. */
void  script_arena_info(size_t *free_bytes, size_t *min_free, size_t *largest_free);
