// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * State and out-of-line parts of the component-test mocks: clock, FreeRTOS
 * task runner, esp_log vprintf hook, NVS store, flash partition. One
 * instance per test process; see the headers in this directory.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "nvs.h"

/* ---- clock / random ------------------------------------------------------ */
int64_t  g_mock_time_us = 1000000;      /* 1 s after "boot" */
uint32_t g_mock_random  = 0x1234ABCDu;

/* ---- FreeRTOS -------------------------------------------------------------- */
mock_rtos_t g_mock_rtos;
static jmp_buf *s_pLeave;               /* set while a task body runs */

void mock_rtos_reset(void)
{
    memset(&g_mock_rtos, 0, sizeof g_mock_rtos);
    g_mock_rtos.stack_watermark = 1024;
    s_pLeave = NULL;
}

void mock_task_leave(void)
{
    if (s_pLeave) longjmp(*s_pLeave, 1);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                   void *arg, UBaseType_t prio, TaskHandle_t *out,
                                   BaseType_t core)
{
    if (g_mock_rtos.task_create_fail > 0) { g_mock_rtos.task_create_fail--; return pdFAIL; }
    if (g_mock_rtos.task_count >= MOCK_MAX_TASKS) return pdFAIL;
    struct mock_task *t = &g_mock_rtos.tasks[g_mock_rtos.task_count++];
    memset(t, 0, sizeof *t);
    t->fn = fn; t->arg = arg; t->stack = stack; t->prio = prio; t->core = core;
    snprintf(t->name, sizeof t->name, "%s", name ? name : "");
    if (out) *out = t;
    return pdPASS;
}

void mock_task_run(TaskHandle_t h)
{
    if (!h || !h->fn) return;
    jmp_buf env;
    jmp_buf *pPrev = s_pLeave;
    struct mock_task *pPrevTask = g_mock_rtos.current;
    s_pLeave = &env;
    g_mock_rtos.current = h;
    if (setjmp(env) == 0) h->fn(h->arg);
    g_mock_rtos.current = pPrevTask;
    s_pLeave = pPrev;
}

void mock_task_delay(TickType_t ticks)
{
    g_mock_rtos.delay_calls++;
    if (g_mock_rtos.delay_hook) {
        if (!g_mock_rtos.delay_hook(ticks)) mock_task_leave();
        return;
    }
    if (s_pLeave && g_mock_rtos.delay_budget-- <= 0) mock_task_leave();
    g_mock_time_us += (int64_t)ticks * 1000;
}

TaskHandle_t mock_task_find(const char *name)
{
    for (int i = g_mock_rtos.task_count - 1; i >= 0; i--)
        if (strcmp(g_mock_rtos.tasks[i].name, name) == 0) return &g_mock_rtos.tasks[i];
    return NULL;
}

/* ---- esp_log vprintf hook -------------------------------------------------- */
static vprintf_like_t s_pfnVprintf;

vprintf_like_t esp_log_set_vprintf(vprintf_like_t fn)
{
    vprintf_like_t pfnPrev = s_pfnVprintf;
    s_pfnVprintf = fn;
    return pfnPrev;
}

int mock_esp_log_write(const char *fmt, ...)
{
    if (!s_pfnVprintf) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = s_pfnVprintf(fmt, ap);
    va_end(ap);
    return n;
}

/* ---- NVS ------------------------------------------------------------------- */
mock_nvs_t g_mock_nvs;

void mock_nvs_reset(void) { memset(&g_mock_nvs, 0, sizeof g_mock_nvs); }

mock_nvs_entry_t *mock_nvs_find(const char *part, const char *ns, const char *key)
{
    for (int i = 0; i < MOCK_NVS_ENTRIES; i++) {
        mock_nvs_entry_t *e = &g_mock_nvs.e[i];
        if (e->used && !strcmp(e->part, part) && !strcmp(e->ns, ns) && !strcmp(e->key, key))
            return e;
    }
    return NULL;
}

int mock_nvs_count(const char *part, const char *ns)
{
    int n = 0;
    for (int i = 0; i < MOCK_NVS_ENTRIES; i++) {
        const mock_nvs_entry_t *e = &g_mock_nvs.e[i];
        if (e->used && !strcmp(e->part, part) && !strcmp(e->ns, ns)) n++;
    }
    return n;
}

void mock_nvs_put(const char *part, const char *ns, const char *key,
                  mock_nvs_type_t type, const void *data, size_t len)
{
    mock_nvs_entry_t *e = mock_nvs_find(part, ns, key);
    for (int i = 0; !e && i < MOCK_NVS_ENTRIES; i++)
        if (!g_mock_nvs.e[i].used) e = &g_mock_nvs.e[i];
    assert(e && len <= MOCK_NVS_VALUE_MAX);
    memset(e, 0, sizeof *e);
    e->used = true;
    snprintf(e->part, sizeof e->part, "%s", part);
    snprintf(e->ns, sizeof e->ns, "%s", ns);
    snprintf(e->key, sizeof e->key, "%s", key);
    e->type = type;
    e->len = len;
    if (len) memcpy(e->data, data, len);
}

esp_err_t nvs_flash_init(void)
{
    int i = g_mock_nvs.flash_init_calls++;
    return i < 4 ? g_mock_nvs.flash_init_ret[i] : ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    g_mock_nvs.flash_erase_calls++;
    for (int i = 0; i < MOCK_NVS_ENTRIES; i++)
        if (!strcmp(g_mock_nvs.e[i].part, NVS_DEFAULT_PART_NAME)) g_mock_nvs.e[i].used = false;
    return ESP_OK;
}

esp_err_t nvs_flash_init_partition(const char *part)
{
    (void)part;
    g_mock_nvs.part_init_calls++;
    return g_mock_nvs.part_init_ret;
}

esp_err_t nvs_open_from_partition(const char *part, const char *ns, nvs_open_mode_t mode,
                                  nvs_handle_t *out)
{
    g_mock_nvs.open_calls++;
    if (g_mock_nvs.fail_open > 0) { g_mock_nvs.fail_open--; return ESP_FAIL; }
    if (mode == NVS_READONLY && mock_nvs_count(part, ns) == 0) return ESP_ERR_NVS_NOT_FOUND;
    for (int i = 0; i < MOCK_NVS_HANDLES; i++) {
        if (g_mock_nvs.h[i].open) continue;
        g_mock_nvs.h[i].open = true;
        g_mock_nvs.h[i].rw = (mode == NVS_READWRITE);
        snprintf(g_mock_nvs.h[i].part, sizeof g_mock_nvs.h[i].part, "%s", part);
        snprintf(g_mock_nvs.h[i].ns, sizeof g_mock_nvs.h[i].ns, "%s", ns);
        *out = (nvs_handle_t)(i + 1);
        return ESP_OK;
    }
    return ESP_FAIL;                    /* handle leak in the code under test */
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    return nvs_open_from_partition(NVS_DEFAULT_PART_NAME, ns, mode, out);
}

void nvs_close(nvs_handle_t h)
{
    if (h >= 1 && h <= MOCK_NVS_HANDLES) g_mock_nvs.h[h - 1].open = false;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    (void)h;
    g_mock_nvs.commit_calls++;
    if (g_mock_nvs.fail_commit > 0) { g_mock_nvs.fail_commit--; return ESP_FAIL; }
    return ESP_OK;
}

/* Entry lookup through an open handle. */
static mock_nvs_entry_t *h_find(nvs_handle_t h, const char *key)
{
    if (h < 1 || h > MOCK_NVS_HANDLES || !g_mock_nvs.h[h - 1].open) return NULL;
    return mock_nvs_find(g_mock_nvs.h[h - 1].part, g_mock_nvs.h[h - 1].ns, key);
}

static esp_err_t h_get(nvs_handle_t h, const char *key, int type, void *out, size_t *len)
{
    if (g_mock_nvs.fail_get_key && !strcmp(g_mock_nvs.fail_get_key, key)) return ESP_FAIL;
    mock_nvs_entry_t *e = h_find(h, key);
    if (!e || e->type != type) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = e->len; return ESP_OK; }
    if (*len < e->len) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, e->data, e->len);
    *len = e->len;
    return ESP_OK;
}

static esp_err_t h_set(nvs_handle_t h, const char *key, int type, const void *v, size_t len)
{
    g_mock_nvs.set_calls++;
    if (h < 1 || h > MOCK_NVS_HANDLES || !g_mock_nvs.h[h - 1].open || !g_mock_nvs.h[h - 1].rw)
        return ESP_FAIL;
    if (g_mock_nvs.set_ok_first > 0) g_mock_nvs.set_ok_first--;
    else if (g_mock_nvs.fail_set > 0) { g_mock_nvs.fail_set--; return ESP_FAIL; }
    if (len > MOCK_NVS_VALUE_MAX) return ESP_FAIL;
    mock_nvs_put(g_mock_nvs.h[h - 1].part, g_mock_nvs.h[h - 1].ns, key, (mock_nvs_type_t)type, v, len);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    g_mock_nvs.erase_key_calls++;
    mock_nvs_entry_t *e = h_find(h, key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    e->used = false;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *o)
{ size_t l = sizeof *o; return h_get(h, k, MOCK_NVS_U8, o, &l); }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{ return h_set(h, k, MOCK_NVS_U8, &v, sizeof v); }
esp_err_t nvs_get_u16(nvs_handle_t h, const char *k, uint16_t *o)
{ size_t l = sizeof *o; return h_get(h, k, MOCK_NVS_U16, o, &l); }
esp_err_t nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v)
{ return h_set(h, k, MOCK_NVS_U16, &v, sizeof v); }
esp_err_t nvs_get_u64(nvs_handle_t h, const char *k, uint64_t *o)
{ size_t l = sizeof *o; return h_get(h, k, MOCK_NVS_U64, o, &l); }
esp_err_t nvs_set_u64(nvs_handle_t h, const char *k, uint64_t v)
{ return h_set(h, k, MOCK_NVS_U64, &v, sizeof v); }
esp_err_t nvs_get_str(nvs_handle_t h, const char *k, char *o, size_t *l)
{ return h_get(h, k, MOCK_NVS_STR, o, l); }
esp_err_t nvs_set_str(nvs_handle_t h, const char *k, const char *v)
{ return h_set(h, k, MOCK_NVS_STR, v, strlen(v) + 1); }
esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *o, size_t *l)
{ return h_get(h, k, MOCK_NVS_BLOB, o, l); }
esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t l)
{ return h_set(h, k, MOCK_NVS_BLOB, v, l); }

/* ---- flash partition ------------------------------------------------------- */
mock_part_t g_mock_part;

void mock_part_reset(bool present, uint32_t size, int subtype, const char *label)
{
    assert(size <= MOCK_PART_MAX);
    memset(&g_mock_part, 0, sizeof g_mock_part);
    memset(g_mock_part.flash, 0xFF, sizeof g_mock_part.flash);
    g_mock_part.present = present;
    g_mock_part.part.type = ESP_PARTITION_TYPE_DATA;
    g_mock_part.part.subtype = subtype;
    g_mock_part.part.size = size;
    snprintf(g_mock_part.part.label, sizeof g_mock_part.part.label, "%s", label);
}

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    if (!g_mock_part.present || type != g_mock_part.part.type ||
        subtype != g_mock_part.part.subtype) return NULL;
    if (label && strcmp(label, g_mock_part.part.label) != 0) return NULL;
    return &g_mock_part.part;
}

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    g_mock_part.read_calls++;
    if (!p || off + n > p->size) return ESP_ERR_INVALID_ARG;
    if (g_mock_part.fail_read > 0) { g_mock_part.fail_read--; return ESP_FAIL; }
    memcpy(dst, g_mock_part.flash + off, n);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    g_mock_part.write_calls++;
    if (!p || off + n > p->size) return ESP_ERR_INVALID_ARG;
    if (g_mock_part.write_ok_first > 0) g_mock_part.write_ok_first--;
    else if (g_mock_part.fail_write > 0) { g_mock_part.fail_write--; return ESP_FAIL; }
    for (size_t i = 0; i < n; i++) g_mock_part.flash[off + i] &= ((const uint8_t *)src)[i];
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    g_mock_part.erase_calls++;
    if (!p || (off & 4095u) || (n & 4095u) || off + n > p->size) return ESP_ERR_INVALID_ARG;
    if (g_mock_part.fail_erase > 0) { g_mock_part.fail_erase--; return ESP_FAIL; }
    memset(g_mock_part.flash + off, 0xFF, n);
    return ESP_OK;
}
