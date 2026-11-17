// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: NVS as an in-memory, typed key/value store with partitions and
 * namespaces, so the components see real round trips, "reboots" (init again
 * without clearing the store) and injected flash faults. Semantics follow
 * ESP-IDF where the components depend on them:
 *   - a READONLY open of a namespace that holds no key fails (NOT_FOUND)
 *   - get with a NULL buffer returns the stored length
 *   - get into a too small buffer fails with INVALID_LENGTH, buffer untouched
 *   - a key of another type is NOT_FOUND
 * Implementation and state: mocks_components.c (g_mock_nvs).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

#define NVS_DEFAULT_PART_NAME "nvs"

#define MOCK_NVS_ENTRIES   192
#define MOCK_NVS_VALUE_MAX 4096
#define MOCK_NVS_HANDLES   8

typedef enum { MOCK_NVS_U8 = 1, MOCK_NVS_U16, MOCK_NVS_U64, MOCK_NVS_STR, MOCK_NVS_BLOB } mock_nvs_type_t;

typedef struct {
    bool    used;
    char    part[16], ns[16], key[16];
    int     type;                        /* mock_nvs_type_t                  */
    size_t  len;                         /* STR: including the NUL           */
    uint8_t data[MOCK_NVS_VALUE_MAX];
} mock_nvs_entry_t;

typedef struct {
    mock_nvs_entry_t e[MOCK_NVS_ENTRIES];
    struct { bool open; bool rw; char part[16], ns[16]; } h[MOCK_NVS_HANDLES];
    /* fault injection */
    int         fail_open;               /* > 0: that many opens fail (ESP_FAIL)       */
    int         set_ok_first;            /* successful set calls before fail_set bites */
    int         fail_set;                /* > 0: that many set calls fail              */
    int         fail_commit;             /* > 0: that many commits fail                */
    const char *fail_get_key;            /* reads of this key fail (ESP_FAIL)          */
    esp_err_t   flash_init_ret[4];       /* results of consecutive nvs_flash_init()    */
    esp_err_t   part_init_ret;           /* result of nvs_flash_init_partition()       */
    /* call counters */
    int open_calls, set_calls, commit_calls, erase_key_calls;
    int flash_init_calls, flash_erase_calls, part_init_calls;
} mock_nvs_t;

extern mock_nvs_t g_mock_nvs;

/* Test helpers. */
void              mock_nvs_reset(void);                  /* empty store, no faults */
mock_nvs_entry_t *mock_nvs_find(const char *part, const char *ns, const char *key);
void              mock_nvs_put(const char *part, const char *ns, const char *key,
                               mock_nvs_type_t type, const void *data, size_t len);
int               mock_nvs_count(const char *part, const char *ns);

/* ESP-IDF API subset. */
esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_erase(void);
esp_err_t nvs_flash_init_partition(const char *part);
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t mode,
                                  nvs_handle_t *out);
void      nvs_close(nvs_handle_t h);
esp_err_t nvs_commit(nvs_handle_t h);
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key);
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out);
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v);
esp_err_t nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *out);
esp_err_t nvs_set_u16(nvs_handle_t h, const char *key, uint16_t v);
esp_err_t nvs_get_u64(nvs_handle_t h, const char *key, uint64_t *out);
esp_err_t nvs_set_u64(nvs_handle_t h, const char *key, uint64_t v);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);
