// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * local_rate_limit — Token-Bucket pro lokaler Session
 * (firmware_server.md §29-§33). Kein eigener Task: Refill wird bei jedem
 * Zugriff aus der monotonen Zeitbasis (esp_timer) nachgerechnet.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define LOCAL_RATE_CAPACITY        20.0f  /* Burst */
#define LOCAL_RATE_REFILL_PER_S     5.0f
#define LOCAL_RATE_STRIKE_WINDOW_US (10 * 1000 * 1000LL)
#define LOCAL_RATE_STRIKES_MAX      3     /* 3 Verstoesse in 10 s -> Disconnect */

/* Per-session bucket state, embedded in local_session_t; touched only by the
 * httpd task (ws_handler), hence no locking.
 *   tokens           current fill (<= LOCAL_RATE_CAPACITY), 1 token per frame
 *   last_refill_us   esp_timer time of the last refill calculation
 *   violations       dropped frames within the current strike window
 *   window_start_us  start of the strike window (0 = no window open) */
typedef struct {
    float    tokens;
    int64_t  last_refill_us;
    uint32_t violations;              /* im aktuellen Fenster */
    int64_t  window_start_us;
} local_rate_limit_t;

/* Full bucket, no strikes — on connection accept (ws_handler GET branch). */
void local_rate_limit_reset(local_rate_limit_t *rl);

/* true = Request erlaubt (Kosten abgebucht). false = verworfen. */
bool local_rate_allow(local_rate_limit_t *rl, float cost);

/* true = Strike-Budget erschoepft -> Session schliessen (§33). */
bool local_rate_violation_note(local_rate_limit_t *rl);
