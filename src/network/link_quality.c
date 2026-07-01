// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "link_quality.h"
#include "link_score.h"
#include "wlan_com.h"
#include "datapoints.h"
#include "event_manager.h"
#include "logging.h"
#include "debug.h"
#include "fountain_proto.h"

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#define TAG "link"

#define LQ_EVENT_RING     16           /* timestamps per sliding window     */
#define LQ_WIN_HOUR_S     3600
#define LQ_WIN_5MIN_S     300
#define LQ_SAMPLE_GOOD_S  60           /* NET_SAMPLE cadence                */
#define LQ_SAMPLE_POOR_S  120          /* throttled on a poor link (§B2)    */

/* lq_ring_t — fixed ring of event timestamps (uptime s) for sliding-window
 * counts; 0 marks an unused slot (ring_push stores 1 for an uptime of 0). */
typedef struct {
    uint32_t aulTs[LQ_EVENT_RING];
    uint8_t  ucIdx;
} lq_ring_t;

/* Module state. Written by link_quality_tick (main_monitor task) and
 * on_session_edge (event dispatch task); s_bSessionUp is the only field shared
 * between the two (volatile). Mirrored into the Net_* datapoints each tick. */
static link_state_t s_stScore;
static lq_ring_t s_stWlanDrops, s_stSessDrops, s_stTxFails;
static uint32_t s_ulPrevWlanDrops;     /* deltas of the cumulative counters */
static uint32_t s_ulPrevTxFail;
static uint32_t s_ulSessionDrops;      /* cumulative (DP)                   */
static volatile bool s_bSessionUp;
static uint32_t s_ulOfflineStartS;     /* uptime when the session dropped   */
static uint32_t s_ulOfflineTotalS;
static uint32_t s_ulLastOfflineS;
static uint32_t s_ulLastSampleS;
static bool s_bPoorReported;

/* up_s — device uptime in whole seconds (esp_timer based).
 *
 * Called by: on_session_edge, link_quality_test_poor_set, link_quality_tick
 */
static uint32_t up_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000ULL); }

/* ring_push — record one event timestamp, overwriting the oldest slot.
 *
 * Called by: on_session_edge (session drops), link_quality_tick (WLAN drops,
 *            TX failures folded from the cumulative counters)
 * Related: ring_count
 */
static void ring_push(lq_ring_t *pstR, uint32_t ulNow)
{
    pstR->aulTs[pstR->ucIdx] = ulNow ? ulNow : 1;
    pstR->ucIdx = (pstR->ucIdx + 1) % LQ_EVENT_RING;
}

/* ring_count — number of recorded events within the last ulWinS seconds.
 *
 * Capped at LQ_EVENT_RING (16) by construction; feeds link_inputs_t.
 * Called by: link_quality_tick
 * Related: ring_push, link_score_step penalty caps
 */
static uint8_t ring_count(const lq_ring_t *pstR, uint32_t ulNow, uint32_t ulWinS)
{
    uint8_t ucN = 0;
    for (int i = 0; i < LQ_EVENT_RING; i++)
        if (pstR->aulTs[i] && ulNow - pstR->aulTs[i] <= ulWinS) ucN++;
    return ucN;
}

/* on_session_edge — track protocol session up/down for offline + drop metrics.
 *
 * EVT_SESSION_READY: close an offline interval (Net_Last_Offline_S).
 * EVT_SESSION_LOST: start an offline interval, count a session drop (cumulative
 * Net_Session_Drops and the 1-h ring that penalises the score).
 * Called by: event bus (subscribed in link_quality_init)
 * Related: task_com cb_on_ready / cb_on_session_lost publish these events;
 *          link_quality_tick consumes s_bSessionUp / the rings
 */
/* Session edges (event-manager dispatch context — keep it short). */
static void on_session_edge(system_event_t eEvent, const void *pvData, size_t szSize)
{
    (void)pvData; (void)szSize;
    uint32_t ulNow = up_s();
    if (eEvent == EVT_SESSION_READY) {
        if (!s_bSessionUp && s_ulOfflineStartS)
            s_ulLastOfflineS = ulNow - s_ulOfflineStartS;
        s_bSessionUp = true;
    } else {                       /* EVT_SESSION_LOST */
        s_bSessionUp = false;
        s_ulOfflineStartS = ulNow;
        s_ulSessionDrops++;
        ring_push(&s_stSessDrops, ulNow);
    }
}

/* link_quality_init — reset the scorer and subscribe to the session events.
 *
 * Requires event_manager_init/start to have run. Always returns true.
 * Called by: main_init (INIT_STEP, after wlan_com_init)
 * Calls: link_state_init, event_manager_subscribe
 * Related: link_quality_tick is driven by main_monitor_cycle from then on
 */
bool link_quality_init(void)
{
    link_state_init(&s_stScore);
    event_manager_subscribe(EVT_SESSION_READY, on_session_edge);
    event_manager_subscribe(EVT_SESSION_LOST,  on_session_edge);
    return true;
}

/* link_quality_poor_get — current hysteresis state (true = POOR).
 *
 * Lock-free read of a bool updated in link_quality_tick.
 * Called by: ota_start (download gate), task_com_fill_log_batch (byte budget)
 * Related: EVT_LINK_STATE_CHANGED carries the same edge to main / pump_task
 */
bool link_quality_poor_get(void) { return s_stScore.poor; }

/* TEST ONLY: forces POOR until the deadline (evaluated in the tick). */
static volatile uint32_t s_ulTestPoorUntilS;

/* link_quality_test_poor_set — TEST ONLY: force POOR for ulSeconds.
 *
 * Sets a deadline; the next link_quality_tick pins poor=true and the EMA to 10
 * until it expires, after which the normal hysteresis recovers. Exercises the
 * whole adaptation chain (records, alert, slow grid, PS suspend, batch budget,
 * OTA gate) on a healthy link.
 * Called by: task_com_apply_command (protocol command "link_fault", duration_steps)
 * Related: s_ulTestPoorUntilS, link_quality_tick
 */
void link_quality_test_poor_set(uint32_t ulSeconds)
{
    s_ulTestPoorUntilS = up_s() + ulSeconds;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "TEST: forcing POOR for %u s", (unsigned)ulSeconds);
}

/* link_quality_tick — one 5-s supervision step (main_monitor task).
 *
 * 1. Fold the cumulative counters (wlan_com_disconnect_count_get,
 *    fountain_proto_tx_stats fail count) into the sliding-window rings.
 * 2. Accumulate offline seconds while no session is up (+5 per tick).
 * 3. Build link_inputs_t (RSSI from esp_wifi_sta_get_ap_info, window counts)
 *    and run the pure link_score_step; apply the test override if armed.
 * 4. Mirror Net_Link_Score/_State/_Session_Drops/_Send_Fail_Count/
 *    _Offline_Seconds/_Last_Offline_S under dp_lock.
 * 5. On a POOR/GOOD edge: publish EVT_LINK_STATE_CHANGED (uint8_t poor), emit
 *    LOG_EVT_LINK_POOR/RECOVERED and — once per POOR phase while a session is
 *    up — a device_alert "link_poor".
 * 6. Emit the LOG_EVT_NET_SAMPLE time-series record every 60 s (120 s on POOR).
 * Called by: main_monitor_cycle
 * Calls: link_score_step, event_manager_publish, fountain_proto_alert_send
 *        (enqueue only, safe from this task), LOG_EMIT2/4
 * Related: consumers of EVT_LINK_STATE_CHANGED: main glue_link_state (slow grid /
 *          PS coordination), pump_task (sample throttling)
 */
void link_quality_tick(void)
{
    uint32_t ulNow = up_s();

    /* Fold the cumulative counters into the sliding windows. */
    uint32_t ulWlan = wlan_com_disconnect_count_get();
    for (; s_ulPrevWlanDrops < ulWlan; s_ulPrevWlanDrops++)
        ring_push(&s_stWlanDrops, ulNow);
    uint32_t ulTxOk = 0, ulTxFail = 0;
    fountain_proto_tx_stats(&ulTxOk, &ulTxFail);
    for (; s_ulPrevTxFail < ulTxFail; s_ulPrevTxFail++)
        ring_push(&s_stTxFails, ulNow);

    /* Offline time accumulates while no session is up. */
    if (!s_bSessionUp) s_ulOfflineTotalS += 5;   /* monitor tick period */

    link_inputs_t stIn = { .rssi_dbm = 0 };
    wifi_ap_record_t stAp;
    if (esp_wifi_sta_get_ap_info(&stAp) == ESP_OK)
        stIn.rssi_dbm = stAp.rssi;
    stIn.wlan_disconnects_1h = ring_count(&s_stWlanDrops, ulNow, LQ_WIN_HOUR_S);
    stIn.session_drops_1h    = ring_count(&s_stSessDrops, ulNow, LQ_WIN_HOUR_S);
    stIn.tx_fails_5m         = ring_count(&s_stTxFails,  ulNow, LQ_WIN_5MIN_S);

    bool bWasPoor = s_stScore.poor;
    (void)link_score_step(&s_stScore, &stIn);     /* raw score unused here */
    if (s_ulTestPoorUntilS) {                 /* injected test degradation */
        if (ulNow < s_ulTestPoorUntilS) {
            s_stScore.poor = true;
            s_stScore.score_ema = 10.0f;      /* keeps hysteresis in POOR  */
        } else {
            s_ulTestPoorUntilS = 0;           /* natural recovery follows  */
        }
    }
    uint8_t ucScore = (uint8_t)s_stScore.score_ema;

    /* Mirror the Net_* datapoints. */
    dp_lock(portMAX_DELAY);
    DP_REF(Net_Link_Score)      = ucScore;
    DP_REF(Net_Link_State)      = s_stScore.poor ? 1 : 0;
    DP_REF(Net_Session_Drops)   = s_ulSessionDrops;
    DP_REF(Net_Send_Fail_Count) = ulTxFail;
    DP_REF(Net_Offline_Seconds) = s_ulOfflineTotalS;
    DP_REF(Net_Last_Offline_S)  = s_ulLastOfflineS;
    dp_unlock();

    /* Edge: POOR entered/left -> record (+ alert when reachable) + event. */
    if (s_stScore.poor != bWasPoor) {
        uint8_t ucPoor = s_stScore.poor ? 1 : 0;
        event_manager_publish(EVT_LINK_STATE_CHANGED, &ucPoor, sizeof(ucPoor));
        if (s_stScore.poor) {
            LOG_EMIT2(LOG_LEVEL_WARN, LOG_MOD_WLAN, LOG_EVT_LINK_POOR,
                      ucScore, stIn.rssi_dbm, "link poor");
            if (s_bSessionUp && !s_bPoorReported) {
                s_bPoorReported = true;
                fountain_proto_alert_send("link_poor", "warning",
                                          "Net_Link_Score", ucScore,
                                          LINK_SCORE_POOR_BELOW,
                                          "wlan link quality degraded");
            }
        } else {
            s_bPoorReported = false;
            LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_WLAN, LOG_EVT_LINK_RECOVERED,
                      ucScore, stIn.rssi_dbm, "link recovered");
        }
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "state -> %s (score %u)",
                s_stScore.poor ? "POOR" : "GOOD", ucScore);
    }

    /* Time-series record: the link-quality HISTORY travels over the log
     * pull (survives offline phases in the ring/flash tier). */
    uint32_t ulRate = s_stScore.poor ? LQ_SAMPLE_POOR_S : LQ_SAMPLE_GOOD_S;
    if (ulNow - s_ulLastSampleS >= ulRate) {
        s_ulLastSampleS = ulNow;
        LOG_EMIT4(LOG_LEVEL_INFO, LOG_MOD_WLAN, LOG_EVT_NET_SAMPLE,
                  stIn.rssi_dbm, ucScore, ulTxFail, s_ulSessionDrops, NULL);
    }
}
