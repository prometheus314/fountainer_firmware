// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Definitions of the mock state (one instance per test process). */
#include "nvs.h"
int     g_mock_nvs_set_blob_count;
uint8_t g_mock_nvs_u8_value;
int     g_mock_nvs_u8_present;
