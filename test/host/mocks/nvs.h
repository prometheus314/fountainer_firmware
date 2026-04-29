// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: NVS als No-op. get_blob liefert NOT_FOUND -> der Store
 * faellt beim Init auf die kompilierten Defaults zurueck. set/commit ok. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

static inline esp_err_t nvs_open(const char *ns, nvs_open_mode_t m, nvs_handle_t *h)
{ (void)ns; (void)m; *h = 1; return ESP_OK; }
static inline esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *o, size_t *l)
{ (void)h; (void)k; (void)o; (void)l; return ESP_ERR_NVS_NOT_FOUND; }
/* Zaehler fuer Tests, die Flash-Schreibvermeidung pruefen (backup unchanged). */
extern int g_mock_nvs_set_blob_count;      /* definiert in mocks/mocks.c */
static inline esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t l)
{ (void)h; (void)k; (void)v; (void)l; g_mock_nvs_set_blob_count++; return ESP_OK; }
static inline esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static inline void      nvs_close(nvs_handle_t h)  { (void)h; }
/* u8-Schluessel (network_config Trial-Marker) als winziger In-Memory-Store:
 * ueberlebt "Reboots" innerhalb des Testprozesses, genau wie echtes NVS. */
extern uint8_t g_mock_nvs_u8_value;        /* definiert in mocks/mocks.c */
extern int     g_mock_nvs_u8_present;
static inline esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *o)
{ (void)h; (void)k; if (!g_mock_nvs_u8_present) return ESP_ERR_NVS_NOT_FOUND; *o = g_mock_nvs_u8_value; return ESP_OK; }
static inline esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{ (void)h; (void)k; g_mock_nvs_u8_value = v; g_mock_nvs_u8_present = 1; return ESP_OK; }
static inline esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{ (void)h; (void)k; g_mock_nvs_u8_present = 0; return ESP_OK; }
static inline esp_err_t nvs_get_u16(nvs_handle_t h, const char *k, uint16_t *o)
{ (void)h; (void)k; (void)o; return ESP_ERR_NVS_NOT_FOUND; }
static inline esp_err_t nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v)
{ (void)h; (void)k; (void)v; return ESP_OK; }
