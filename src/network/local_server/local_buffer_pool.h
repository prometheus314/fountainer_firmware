// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_buffer_pool — fester RX-Frame-Pool des lokalen WSS-Servers
 * (firmware_server.md §24-§26): Netzwerkdaten duerfen keinen
 * unkontrollierten Heap-Verbrauch verursachen; die Queues transportieren
 * nur Deskriptoren, die Nutzdaten liegen hier.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 4 x 4 KB -> 2 x 2 KB. Requests are small (dp_read
 * lists, dp_write batches <= ~1.5 KB, script chunks <= 700 B); replies are
 * built on the heap and never pass through this pool. */
#define LOCAL_MAX_FRAME_SIZE  2048
#define LOCAL_FRAME_POOL_COUNT   2   /* 4 KB statisch */

/* One RX frame: `length` payload bytes in `data`, NUL-terminated by the
 * receiver (ws_handler), so `data` can be handed to cJSON directly. */
typedef struct {
    uint16_t length;
    uint8_t  data[LOCAL_MAX_FRAME_SIZE];
} local_frame_t;

/* Create the pool mutex (once) and mark all frames free. From local_server_init. */
void local_buffer_pool_init(void);

/* NULL wenn erschoepft (Ueberlast — Zaehler fuehrt der Aufrufer). */
/* acquire: httpd task (ws_handler); release: worker task after processing, or
 * the httpd task on enqueue/recv failure. Mutex-protected, never blocks long. */
local_frame_t *local_buffer_acquire(void);
void           local_buffer_release(local_frame_t *frame);
