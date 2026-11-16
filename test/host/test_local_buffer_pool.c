// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/local_server/local_buffer_pool.c — the fixed RX
 * frame pool of the local maintenance server: exhaustion returns NULL (never
 * blocks), released frames become available again, the pool lock is always
 * given back.
 */
#include <string.h>
#include "tcheck.h"
#include "local_buffer_pool.h"
#include "mock_net.h"

int64_t g_mock_time_us = 1000000;

int main(void)
{
    mock_net_reset();
    local_buffer_pool_init();

    local_frame_t *apst[LOCAL_FRAME_POOL_COUNT + 1];
    bool bDistinct = true;
    for (int i = 0; i < LOCAL_FRAME_POOL_COUNT; i++) {
        apst[i] = local_buffer_acquire();
        TCHECK(apst[i] != NULL, "acquire %d succeeds", i);
        for (int k = 0; k < i; k++) if (apst[k] == apst[i]) bDistinct = false;
    }
    TCHECK(bDistinct, "every acquired frame is a different buffer");
    TCHECK(local_buffer_acquire() == NULL, "exhausted pool returns NULL instead of blocking");
    TCHECK(local_buffer_acquire() == NULL, "and stays exhausted");

    /* The buffers do not overlap: fill each completely with its own pattern. */
    for (int i = 0; i < LOCAL_FRAME_POOL_COUNT; i++) {
        memset(apst[i]->data, 0xA0 + i, sizeof apst[i]->data);
        apst[i]->length = (uint16_t)(LOCAL_MAX_FRAME_SIZE - 1);
    }
    bool bIntact = true;
    for (int i = 0; i < LOCAL_FRAME_POOL_COUNT; i++)
        for (size_t k = 0; k < sizeof apst[i]->data; k++)
            if (apst[i]->data[k] != (uint8_t)(0xA0 + i)) bIntact = false;
    TCHECK(bIntact, "frames are disjoint (%d bytes each)", LOCAL_MAX_FRAME_SIZE);
    TCHECK(sizeof apst[0]->data == LOCAL_MAX_FRAME_SIZE, "data capacity = LOCAL_MAX_FRAME_SIZE");
    TCHECK(LOCAL_MAX_FRAME_SIZE - 1 <= UINT16_MAX, "largest accepted frame fits the length field");

    /* Release one -> exactly that one comes back. */
    local_buffer_release(apst[0]);
    local_frame_t *pstAgain = local_buffer_acquire();
    TCHECK(pstAgain == apst[0], "released frame is handed out again");
    TCHECK(local_buffer_acquire() == NULL, "still only one was free");

    local_buffer_release(NULL);
    TCHECK(local_buffer_acquire() == NULL, "release(NULL) is a no-op");

    /* Releasing the last frame frees the last slot, not the first. */
    local_buffer_release(apst[LOCAL_FRAME_POOL_COUNT - 1]);
    TCHECK(local_buffer_acquire() == apst[LOCAL_FRAME_POOL_COUNT - 1], "release frees the matching slot");

    /* Double release is harmless (slot simply stays free). */
    local_buffer_release(apst[0]);
    local_buffer_release(apst[0]);
    TCHECK(local_buffer_acquire() == apst[0] && local_buffer_acquire() == NULL,
           "double release does not create a second free slot");

    /* Re-init (server restart) marks everything free again. */
    local_buffer_pool_init();
    int n = 0;
    while (n < 10 && local_buffer_acquire()) n++;
    TCHECK(n == LOCAL_FRAME_POOL_COUNT, "init frees all %d frames", LOCAL_FRAME_POOL_COUNT);

    /* 10000 acquire/release cycles: no slot leaks, the lock is never left taken
     * (a leaked lock would abort the test in the semaphore mock). */
    local_buffer_pool_init();
    bool bOk = true;
    for (int i = 0; i < 10000; i++) {
        local_frame_t *a = local_buffer_acquire();
        local_frame_t *b = (i & 1) ? local_buffer_acquire() : NULL;
        if (!a || ((i & 1) && !b)) bOk = false;
        local_buffer_release(b);
        local_buffer_release(a);
    }
    TCHECK(bOk, "10000 acquire/release cycles without a leak");
    return tcheck_summary("local_buffer_pool");
}
