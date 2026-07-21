// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "local_buffer_pool.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* local_buffer_pool — fixed pool of LOCAL_FRAME_POOL_COUNT (2) RX frames of
 * LOCAL_MAX_FRAME_SIZE (2 KiB) each, statically allocated (4 KiB). Frames are
 * acquired in the httpd task (ws_handler) and released in the local_worker
 * task after local_protocol_on_frame; s_hLock serialises the use-map. */
static local_frame_t     s_astPool[LOCAL_FRAME_POOL_COUNT];
static bool              s_abUsed[LOCAL_FRAME_POOL_COUNT];
static SemaphoreHandle_t s_hLock;

/* local_buffer_pool_init — create the mutex (once) and mark all frames free.
 *
 * Called by: local_server_init
 */
void local_buffer_pool_init(void)
{
    if (!s_hLock) s_hLock = xSemaphoreCreateMutex();
    memset(s_abUsed, 0, sizeof s_abUsed);
}

/* local_buffer_acquire — take the first free frame; NULL when the pool is empty.
 *
 * Exhaustion means overload: the caller drains the frame and counts it
 * (local_server s_stStats.queue_overflows); nothing blocks.
 * Called by: local_server ws_handler (httpd task)
 * Related: local_buffer_release
 */
local_frame_t *local_buffer_acquire(void)
{
    local_frame_t *pstFrame = NULL;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    for (int i = 0; i < LOCAL_FRAME_POOL_COUNT; i++) {
        if (!s_abUsed[i]) {
            s_abUsed[i] = true;
            pstFrame = &s_astPool[i];
            break;
        }
    }
    xSemaphoreGive(s_hLock);
    return pstFrame;
}

/* local_buffer_release — return a frame to the pool (NULL tolerated).
 *
 * The frame pointer must come from this pool (index = pointer difference).
 * Called by: local_server worker_task (after processing), desc_enqueue (queue
 *            full), ws_handler (recv failure)
 */
void local_buffer_release(local_frame_t *frame)
{
    if (!frame) return;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    s_abUsed[frame - s_astPool] = false;
    xSemaphoreGive(s_hLock);
}
