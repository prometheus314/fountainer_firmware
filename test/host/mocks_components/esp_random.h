// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: esp_random() returns a value chosen by the test.
 */
#pragma once
#include <stdint.h>

extern uint32_t g_mock_random;          /* defined in mocks_components.c */
static inline uint32_t esp_random(void) { return g_mock_random; }
