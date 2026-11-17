// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: ONE data partition in RAM with NOR semantics (erase -> 0xFF in
 * 4-KiB sectors, a write can only clear bits), switchable presence and
 * fault injection for read/write/erase. State: g_mock_part
 * (mocks_components.c); mock_part_reset() erases it and sets size + label.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define ESP_PARTITION_TYPE_DATA 1
#define MOCK_PART_MAX (128u * 1024u)

typedef struct {
    int      type, subtype;
    uint32_t address, size;
    char     label[17];
} esp_partition_t;

typedef struct {
    bool            present;
    esp_partition_t part;
    uint8_t         flash[MOCK_PART_MAX];
    /* fault injection */
    int fail_read;               /* > 0: that many reads fail                */
    int write_ok_first;          /* successful writes before fail_write bites */
    int fail_write;              /* > 0: that many writes fail               */
    int fail_erase;              /* > 0: that many erases fail               */
    /* call counters */
    int read_calls, write_calls, erase_calls;
} mock_part_t;

extern mock_part_t g_mock_part;

void mock_part_reset(bool present, uint32_t size, int subtype, const char *label);

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label);
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n);
esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n);
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n);
