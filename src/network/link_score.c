// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "link_score.h"

/* link_state_init — reset the scorer: EMA at 100 (optimistic), state GOOD.
 *
 * Called by: link_quality_init, test/host/test_link_score.c
 * Related: link_score_step
 */
void link_state_init(link_state_t *st)
{
    st->score_ema = 100.0f;        /* start optimistic: no penalty history */
    st->poor = false;
}

/* rssi_base — RSSI (dBm) to the 0..100 base score.
 *
 * 0 dBm means "no link/unknown" and scores 0; >= -60 -> 100, <= -90 -> 0,
 * linear in between.
 * Called by: link_score_step
 */
static int rssi_base(int8_t rssi)
{
    if (rssi == 0)   return 0;     /* no link / unknown = worst            */
    if (rssi >= -60) return 100;
    if (rssi <= -90) return 0;
    return (int)((rssi + 90) * 100 / 30);      /* linear -90..-60 -> 0..100 */
}

/* cap — clamp a (negative) penalty so it never exceeds `lo` (e.g. -30).
 *
 * Called by: link_score_step
 */
static int cap(int v, int lo) { return v < lo ? lo : v; }

/* link_score_step — one scoring step (pure).
 *
 * raw = rssi_base - 15/WLAN disconnect (1 h, cap -30) - 10/session drop (1 h,
 * cap -30) - 2/dropped TX frame (5 min, cap -20), clamped to 0..100; folded
 * into the EMA (alpha 0.3). Hysteresis: POOR below 40, GOOD again above 55.
 * Returns the raw (unsmoothed) score; the state lives in *st.
 * Called by: link_quality_tick (inputs from the sliding-window rings),
 *            test/host/test_link_score.c
 * Calls: rssi_base, cap
 * Related: LINK_SCORE_POOR_BELOW / GOOD_ABOVE / EMA_ALPHA (link_score.h)
 */
uint8_t link_score_step(link_state_t *st, const link_inputs_t *in)
{
    int score = rssi_base(in->rssi_dbm);
    score += cap(-15 * (int)in->wlan_disconnects_1h, -30);
    score += cap(-10 * (int)in->session_drops_1h,    -30);
    score += cap( -2 * (int)in->tx_fails_5m,         -20);
    if (score < 0)   score = 0;
    if (score > 100) score = 100;

    st->score_ema = LINK_SCORE_EMA_ALPHA * (float)score +
                    (1.0f - LINK_SCORE_EMA_ALPHA) * st->score_ema;

    if (st->poor) {
        if (st->score_ema > LINK_SCORE_GOOD_ABOVE) st->poor = false;
    } else {
        if (st->score_ema < LINK_SCORE_POOR_BELOW) st->poor = true;
    }
    return (uint8_t)score;
}
