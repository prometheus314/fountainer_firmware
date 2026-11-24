// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Mock-Zustaende + Stubs der Scripting-Host-Tests: NVS, Uhr, Logging-Senke,
 * multi_heap (budgetierter malloc fuer die Duktape-Arena). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"
#include "esp_partition.h"
#include "logging.h"
#include "esp_timer.h"
#include "multi_heap.h"

nvs_mock_t  g_nvs_mock;
part_mock_t g_part_mock;                 /* present = 0 -> NVS-Stufe */
int64_t    g_mock_time_us;
int64_t    g_mock_time_step_us;

int64_t esp_timer_get_time(void)
{
    g_mock_time_us += g_mock_time_step_us;
    return g_mock_time_us;
}

/* Logging-Senke: zaehlt Emits und merkt sich das letzte Ereignis. */
int      g_log_emit_calls;
uint16_t g_log_last_ev;
uint8_t  g_log_last_lvl;
char     g_log_last_txt[64];

bool logging_is_enabled_fast(log_level_t l) { (void)l; return true; }
bool logging_emit(log_level_t l, uint8_t mod, uint16_t ev, const int32_t *args,
                  uint8_t argc, const char *txt)
{
    (void)mod; (void)args; (void)argc;
    g_log_emit_calls++;
    g_log_last_ev  = ev;
    g_log_last_lvl = (uint8_t)l;
    strncpy(g_log_last_txt, txt ? txt : "", sizeof g_log_last_txt - 1);
    return true;
}

/* ---- multi_heap-Mock: Budget = registrierte Groesse, 16-Byte-Header mit
 *      der Nutzgroesse vor jedem Block. */
struct mh_mock g_mh_mock;
#define MH_HDR 16u

multi_heap_handle_t multi_heap_register(void *start, size_t size)
{
    (void)start;
    memset(&g_mh_mock, 0, sizeof g_mh_mock);
    g_mh_mock.cap = size;
    g_mh_mock.min_free = size;
    return &g_mh_mock;
}
void multi_heap_set_lock(multi_heap_handle_t h, void *lock) { (void)h; (void)lock; }

static void track(multi_heap_handle_t h)
{
    size_t fr = h->cap - h->used;
    if (fr < h->min_free) h->min_free = fr;
}

void *multi_heap_malloc(multi_heap_handle_t h, size_t size)
{
    if (!h || size == 0 || h->used + size + MH_HDR > h->cap) return NULL;
    uint8_t *p = malloc(size + MH_HDR);
    if (!p) return NULL;
    memcpy(p, &size, sizeof size);
    h->used += size + MH_HDR;
    h->allocs++;
    track(h);
    return p + MH_HDR;
}

void multi_heap_free(multi_heap_handle_t h, void *p)
{
    if (!h || !p) return;
    uint8_t *b = (uint8_t *)p - MH_HDR;
    size_t size; memcpy(&size, b, sizeof size);
    h->used -= size + MH_HDR;
    h->frees++;
    free(b);
}

void *multi_heap_realloc(multi_heap_handle_t h, void *p, size_t size)
{
    if (!p) return multi_heap_malloc(h, size);
    if (size == 0) { multi_heap_free(h, p); return NULL; }
    size_t old; memcpy(&old, (uint8_t *)p - MH_HDR, sizeof old);
    if (size > old && h->used + (size - old) > h->cap) return NULL;
    void *n = multi_heap_malloc(h, size);
    if (!n) return NULL;
    memcpy(n, p, old < size ? old : size);
    multi_heap_free(h, p);
    return n;
}

void multi_heap_get_info(multi_heap_handle_t h, multi_heap_info_t *info)
{
    memset(info, 0, sizeof *info);
    if (!h) return;
    info->total_free_bytes      = h->cap - h->used;
    info->total_allocated_bytes = h->used;
    info->largest_free_block    = h->cap - h->used;
    info->minimum_free_bytes    = h->min_free;
}
