// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock fuer die Scripting-Tests: NVS als kleiner In-Memory-Store
 * (Key -> Blob), damit script_store.c echte Roundtrips, "Reboots" (erneutes
 * init ohne Loeschen) und Fehlerinjektion (naechstes set_blob schlaegt fehl)
 * erfaehrt. Ersetzt test/host/mocks/nvs.h ueber die Include-Reihenfolge. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"

#ifndef ESP_ERR_NVS_INVALID_LENGTH
#define ESP_ERR_NVS_INVALID_LENGTH   0x110A
#endif
#ifndef ESP_ERR_NVS_NOT_ENOUGH_SPACE
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE 0x1105
#endif

typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

#define NVS_MOCK_KEYS     16
#define NVS_MOCK_BLOB_MAX 8192

typedef struct {
    char    ns[16];
    char    key[16];
    size_t  len;
    uint8_t data[NVS_MOCK_BLOB_MAX];
    int     used;
} nvs_mock_entry_t;

typedef struct {
    nvs_mock_entry_t e[NVS_MOCK_KEYS];
    int  fail_next_set;     /* >0: so viele set_blob-Aufrufe schlagen fehl */
    int  fail_open;         /* 1: nvs_open schlaegt fehl */
    int  set_calls, erase_calls, commit_calls;
    char cur_ns[16];
} nvs_mock_t;

extern nvs_mock_t g_nvs_mock;          /* definiert in mocks_scripting.c */

static inline void nvs_mock_reset(void) { memset(&g_nvs_mock, 0, sizeof g_nvs_mock); }

static inline nvs_mock_entry_t *nvs_mock_find(const char *key, int create)
{
    for (int i = 0; i < NVS_MOCK_KEYS; i++) {
        nvs_mock_entry_t *x = &g_nvs_mock.e[i];
        if (x->used && !strcmp(x->ns, g_nvs_mock.cur_ns) && !strcmp(x->key, key)) return x;
    }
    if (!create) return NULL;
    for (int i = 0; i < NVS_MOCK_KEYS; i++) {
        nvs_mock_entry_t *x = &g_nvs_mock.e[i];
        if (!x->used) {
            x->used = 1;
            strncpy(x->ns, g_nvs_mock.cur_ns, sizeof x->ns - 1);
            strncpy(x->key, key, sizeof x->key - 1);
            x->len = 0;
            return x;
        }
    }
    return NULL;
}

static inline esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h)
{
    (void)m;
    if (g_nvs_mock.fail_open) return ESP_FAIL;
    strncpy(g_nvs_mock.cur_ns, ns, sizeof g_nvs_mock.cur_ns - 1);
    *h = 1;
    return ESP_OK;
}
static inline esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *o, size_t *l)
{
    (void)h;
    nvs_mock_entry_t *x = nvs_mock_find(k, 0);
    if (!x) return ESP_ERR_NVS_NOT_FOUND;
    if (!o) { *l = x->len; return ESP_OK; }
    if (*l < x->len) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(o, x->data, x->len);
    *l = x->len;
    return ESP_OK;
}
static inline esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t l)
{
    (void)h;
    g_nvs_mock.set_calls++;
    if (g_nvs_mock.fail_next_set > 0) { g_nvs_mock.fail_next_set--; return ESP_FAIL; }
    if (l > NVS_MOCK_BLOB_MAX) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    nvs_mock_entry_t *x = nvs_mock_find(k, 1);
    if (!x) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    memcpy(x->data, v, l);
    x->len = l;
    return ESP_OK;
}
static inline esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    (void)h;
    g_nvs_mock.erase_calls++;
    nvs_mock_entry_t *x = nvs_mock_find(k, 0);
    if (!x) return ESP_ERR_NVS_NOT_FOUND;
    x->used = 0;
    return ESP_OK;
}
static inline esp_err_t nvs_commit(nvs_handle_t h) { (void)h; g_nvs_mock.commit_calls++; return ESP_OK; }
static inline void      nvs_close(nvs_handle_t h)  { (void)h; }
/* u8/u16 wie im Basis-Mock (network_config nutzt sie; hier ungenutzt). */
static inline esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *o)
{ (void)h; (void)k; (void)o; return ESP_ERR_NVS_NOT_FOUND; }
static inline esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{ (void)h; (void)k; (void)v; return ESP_OK; }
static inline esp_err_t nvs_get_u16(nvs_handle_t h, const char *k, uint16_t *o)
{ (void)h; (void)k; (void)o; return ESP_ERR_NVS_NOT_FOUND; }
static inline esp_err_t nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v)
{ (void)h; (void)k; (void)v; return ESP_OK; }
