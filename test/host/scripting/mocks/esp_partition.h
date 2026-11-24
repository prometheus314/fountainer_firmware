// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock fuer esp_partition: EINE 64-kB-Datenpartition im RAM mit
 * NOR-Semantik (erase -> 0xFF, write kann nur Bits loeschen, Erase nur
 * sektorweise 4096), abschaltbar (present = 0 -> NVS-Stufe) und mit
 * Fehlerinjektion fuer Write/Erase. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"

#define ESP_PARTITION_TYPE_DATA 1
#define PART_MOCK_SIZE (64u * 1024u)

typedef struct {
    int      type, subtype;
    uint32_t address, size;
    char     label[17];
} esp_partition_t;

typedef struct {
    int             present;
    esp_partition_t part;
    uint8_t         flash[PART_MOCK_SIZE];
    int             fail_write, fail_erase;    /* >0: so viele Aufrufe schlagen fehl */
    int             write_calls, erase_calls, read_calls;
} part_mock_t;

extern part_mock_t g_part_mock;              /* definiert in mocks_scripting.c */

static inline void part_mock_reset(int present)
{
    memset(&g_part_mock, 0, sizeof g_part_mock);
    memset(g_part_mock.flash, 0xFF, sizeof g_part_mock.flash);
    g_part_mock.present = present;
    g_part_mock.part.type = ESP_PARTITION_TYPE_DATA;
    g_part_mock.part.subtype = 0x41;
    g_part_mock.part.address = 0xf50000;
    g_part_mock.part.size = PART_MOCK_SIZE;
    strcpy(g_part_mock.part.label, "script");
}

static inline const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    (void)type; (void)subtype; (void)label;
    return g_part_mock.present ? &g_part_mock.part : NULL;
}

static inline esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    g_part_mock.read_calls++;
    if (!p || off + n > p->size) return ESP_ERR_INVALID_ARG;
    memcpy(dst, g_part_mock.flash + off, n);
    return ESP_OK;
}

static inline esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    g_part_mock.write_calls++;
    if (!p || off + n > p->size) return ESP_ERR_INVALID_ARG;
    if (g_part_mock.fail_write > 0) { g_part_mock.fail_write--; return ESP_FAIL; }
    for (size_t i = 0; i < n; i++) g_part_mock.flash[off + i] &= ((const uint8_t *)src)[i];
    return ESP_OK;
}

static inline esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    g_part_mock.erase_calls++;
    if (!p || (off & 4095u) || (n & 4095u) || off + n > p->size) return ESP_ERR_INVALID_ARG;
    if (g_part_mock.fail_erase > 0) { g_part_mock.fail_erase--; return ESP_FAIL; }
    memset(g_part_mock.flash + off, 0xFF, n);
    return ESP_OK;
}
