// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: heap_caps als konstante Werte. */
#pragma once
#include <stddef.h>

#define MALLOC_CAP_DEFAULT 0
#define MALLOC_CAP_8BIT    (1 << 2)

static inline size_t heap_caps_get_largest_free_block(unsigned caps)
{ (void)caps; return 80000u; }
