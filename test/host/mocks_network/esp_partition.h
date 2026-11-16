// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: one update partition backed by a RAM image (mock_net.h). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint32_t address;
    uint32_t size;
    char     label[17];
} esp_partition_t;

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n);
