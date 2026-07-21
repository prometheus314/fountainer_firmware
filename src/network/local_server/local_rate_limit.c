// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "local_rate_limit.h"

#include "esp_timer.h"

/* local_rate_limit — per-session token bucket (20 burst, 5 tokens/s refill)
 * plus a strike window (3 violations within 10 s -> close). All functions run
 * in the httpd task (ws_handler) for one session; no locking needed. */

/* local_rate_limit_reset — full bucket, no strikes; call on connection accept.
 *
 * Called by: local_server ws_handler (HTTP_GET branch)
 */
void local_rate_limit_reset(local_rate_limit_t *rl)
{
    rl->tokens = LOCAL_RATE_CAPACITY;
    rl->last_refill_us = esp_timer_get_time();
    rl->violations = 0;
    rl->window_start_us = 0;
}

/* local_rate_allow — refill by elapsed time, then try to pay `cost` tokens.
 *
 * Returns true and debits the bucket when enough tokens are available; false
 * (request must be dropped) otherwise. Refill is capped at LOCAL_RATE_CAPACITY.
 * Called by: local_server ws_handler (cost 1.0 per text frame)
 * Related: local_rate_violation_note (called on a false result)
 */
bool local_rate_allow(local_rate_limit_t *rl, float cost)
{
    const int64_t llNow = esp_timer_get_time();
    const float flDelta = (float)(llNow - rl->last_refill_us) / 1e6f;
    rl->last_refill_us = llNow;
    rl->tokens += flDelta * LOCAL_RATE_REFILL_PER_S;
    if (rl->tokens > LOCAL_RATE_CAPACITY) rl->tokens = LOCAL_RATE_CAPACITY;
    if (rl->tokens < cost) return false;
    rl->tokens -= cost;
    return true;
}

/* local_rate_violation_note — count a dropped frame in the 10-s strike window.
 *
 * Opens a new window when none is active or the old one expired. Returns true
 * once LOCAL_RATE_STRIKES_MAX (3) violations accumulate -> caller closes the
 * session (forced disconnect).
 * Called by: local_server ws_handler
 */
bool local_rate_violation_note(local_rate_limit_t *rl)
{
    const int64_t llNow = esp_timer_get_time();
    if (rl->window_start_us == 0 ||
        llNow - rl->window_start_us > LOCAL_RATE_STRIKE_WINDOW_US) {
        rl->window_start_us = llNow;
        rl->violations = 0;
    }
    return ++rl->violations >= LOCAL_RATE_STRIKES_MAX;
}
