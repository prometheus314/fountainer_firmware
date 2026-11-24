// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: multi_heap (ESP-IDF heap component) als budgetierter
 * malloc-Wrapper. Die Arena-Groesse wird als Budget uebernommen, damit die
 * Engine-Tests "Arena erschoepft" wirklich erreichen; Statistik wie im
 * Original (frei / minimal frei / groesster Block). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t total_free_bytes;
    size_t total_allocated_bytes;
    size_t largest_free_block;
    size_t minimum_free_bytes;
} multi_heap_info_t;

typedef struct mh_mock {
    size_t cap, used, min_free;
    int    allocs, frees;
} *multi_heap_handle_t;

extern struct mh_mock g_mh_mock;

multi_heap_handle_t multi_heap_register(void *start, size_t size);
void  multi_heap_set_lock(multi_heap_handle_t h, void *lock);
void *multi_heap_malloc(multi_heap_handle_t h, size_t size);
void *multi_heap_realloc(multi_heap_handle_t h, void *p, size_t size);
void  multi_heap_free(multi_heap_handle_t h, void *p);
void  multi_heap_get_info(multi_heap_handle_t h, multi_heap_info_t *info);
