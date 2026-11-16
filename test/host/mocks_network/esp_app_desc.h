// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: application descriptor with a fixed version string. */
#pragma once

typedef struct {
    char version[32];
} esp_app_desc_t;

static inline const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t s_stDesc = { .version = "9.8.7-host" };
    return &s_stDesc;
}
