// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/network/link_quality.c (with the real link_score.c and the
 * real datapoint store): sliding-window bookkeeping of WLAN drops, session
 * drops and TX failures, offline accounting, the Net_* datapoint mirror, the
 * POOR/GOOD edge handling (event, log records, device_alert) and the
 * NET_SAMPLE cadence. RSSI, the cumulative counters and the clock are mocks;
 * the module is ticked every 5 s like main_monitor_cycle does.
 */
#include <string.h>
#include "tcheck.h"
#include "datapoints.h"
#include "link_quality.h"
#include "link_score.h"
#include "logging.h"
#include "mock_net.h"
#include "stubs_common.h"

/* ---- test doubles ------------------------------------------------------------ */
static uint32_t s_ulWlanDrops, s_ulTxFail;
uint32_t wlan_com_disconnect_count_get(void) { return s_ulWlanDrops; }
void fountain_proto_tx_stats(uint32_t *ok, uint32_t *fail)
{
    if (ok) *ok = 1000;
    if (fail) *fail = s_ulTxFail;
}

/* ---- helpers ------------------------------------------------------------------- */
static int s_slSamples, s_slPoorRecs, s_slRecoveredRecs;

/* One monitor cycle: 5 s later, tick, count the records it emitted. */
static void tick(void)
{
    g_mock_time_us += 5000000;
    int before = g_stub.emit_calls;
    link_quality_tick();
    /* a tick emits at most an edge record and/or a sample; classify the last one
     * and, when two were emitted, the edge record came first */
    int n = g_stub.emit_calls - before;
    if (n > 0 && g_stub.emit_last_ev == LOG_EVT_NET_SAMPLE) { s_slSamples++; n--; }
    if (n > 0) {
        if (DP_REF(Net_Link_State)) s_slPoorRecs++; else s_slRecoveredRecs++;
    }
}
static void ticks(int n) { while (n-- > 0) tick(); }
/* The datapoint is the truncated EMA: a score approached from below reads one
 * point low (69.99 -> 69), so compare with a tolerance of 1. */
static bool score_is(int want)
{
    int have = DP_REF(Net_Link_Score);
    return have == want || have == want - 1;
}
static void rssi(int8_t dbm) { g_mn.wifi_ap_info_ret = ESP_OK; g_mn.wifi_rssi = dbm; }
static void no_ap(void) { g_mn.wifi_ap_info_ret = ESP_FAIL; }
/* Let every sliding window run empty and the EMA settle on a perfect link. */
static void settle(void)
{
    rssi(-50);
    g_mock_time_us += 3700LL * 1000000;
    ticks(12);
}

int main(void)
{
    stub_reset();
    mock_net_reset();
    dp_init(NULL);
    g_mock_time_us = 0;                          /* tick right at boot */

    TCHECK(link_quality_init(), "init ok");
    TCHECK(g_stub.subs_n == 2 && !link_quality_poor_get(), "init: subscribed to the session events, state GOOD");

    /* ---- healthy link -------------------------------------------------------- */
    rssi(-50);
    ticks(3);
    TCHECK(score_is(100) && DP_REF(Net_Link_State) == 0, "RSSI -50 dBm: score 100, GOOD");
    TCHECK(g_stub.publish_count[EVT_LINK_STATE_CHANGED] == 0 && g_stub.alert_calls == 0,
           "healthy link: no edge event, no alert");
    TCHECK(DP_REF(Net_Offline_Seconds) == 15, "no session since boot: offline time accumulates (5 s per tick)");
    TCHECK(DP_REF(Net_Session_Drops) == 0 && DP_REF(Net_Last_Offline_S) == 0, "no drop counted yet");

    /* ---- session edges / offline accounting ------------------------------------- */
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    ticks(4);
    TCHECK(DP_REF(Net_Offline_Seconds) == 15, "session up: offline time stands still");
    TCHECK(DP_REF(Net_Last_Offline_S) == 0, "first session after boot is no 'offline interval'");
    stub_deliver(EVT_SESSION_LOST, NULL, 0);
    ticks(6);                                    /* 30 s offline */
    TCHECK(DP_REF(Net_Session_Drops) == 1 && DP_REF(Net_Offline_Seconds) == 45, "session lost: drop counted, offline time runs");
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    tick();
    TCHECK(DP_REF(Net_Last_Offline_S) == 30, "session back: length of the last offline interval");
    TCHECK(DP_REF(Net_Link_Score) < 100 && DP_REF(Net_Link_Score) >= 90, "one session drop costs 10 points (EMA %u)",
           (unsigned)DP_REF(Net_Link_Score));

    /* ---- penalties and their caps ----------------------------------------------- */
    settle();
    TCHECK(score_is(100), "penalties age out after one hour");
    s_ulWlanDrops += 1;
    ticks(30);
    TCHECK(score_is(85), "1 WLAN disconnect in the last hour: 85");
    s_ulWlanDrops += 1;
    ticks(30);
    TCHECK(score_is(70), "2 WLAN disconnects: 70");
    s_ulWlanDrops += 5;
    ticks(30);
    TCHECK(score_is(70) && !link_quality_poor_get(), "7 WLAN disconnects: capped at -30");
    s_ulTxFail += 3;
    ticks(30);
    TCHECK(score_is(64) && DP_REF(Net_Send_Fail_Count) == 3, "3 dropped frames: -6, counter mirrored");
    g_mock_time_us += 301LL * 1000000;           /* TX failures only count for 5 min */
    ticks(30);
    TCHECK(score_is(70), "TX failures age out after 5 minutes");

    /* A burst far beyond the ring size must not overflow anything. */
    settle();
    s_ulTxFail += 100000;
    s_ulWlanDrops += 40;
    ticks(40);
    TCHECK(score_is(50) && DP_REF(Net_Send_Fail_Count) == 100003,
           "burst of 100000 TX failures + 40 disconnects: both penalties capped (score 50)");

    /* ---- POOR / GOOD edges ---------------------------------------------------------- */
    settle();
    stub_reset();
    link_quality_init();                         /* re-subscribe after stub_reset, scorer fresh */
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    s_slPoorRecs = s_slRecoveredRecs = 0;
    no_ap();                                     /* RSSI unknown -> raw score 0 */
    ticks(2);                                    /* EMA 70, 49 */
    TCHECK(!link_quality_poor_get() && DP_REF(Net_Link_State) == 0, "EMA 49: still GOOD (threshold 40)");
    tick();                                      /* EMA 34.3 */
    TCHECK(link_quality_poor_get() && DP_REF(Net_Link_State) == 1 && DP_REF(Net_Link_Score) == 34, "EMA 34: POOR");
    TCHECK(g_stub.publish_count[EVT_LINK_STATE_CHANGED] == 1 && g_stub.publish_payload[0] == 1,
           "POOR edge: EVT_LINK_STATE_CHANGED(1)");
    TCHECK(s_slPoorRecs == 1, "POOR edge: LINK_POOR record");
    TCHECK(g_stub.alert_calls == 1 && !strcmp(g_stub.alert_last_code, "link_poor") &&
           !strcmp(g_stub.alert_last_sev, "warning") && g_stub.alert_last_value == 34,
           "POOR edge with a session: device_alert link_poor");
    ticks(20);
    TCHECK(g_stub.publish_count[EVT_LINK_STATE_CHANGED] == 1 && g_stub.alert_calls == 1 && s_slPoorRecs == 1,
           "staying POOR: no further events, records or alerts");
    TCHECK(DP_REF(Net_Link_Score) == 0, "score runs down to 0");

    rssi(-75);                                   /* raw 50: between the thresholds */
    ticks(30);
    TCHECK(link_quality_poor_get() && DP_REF(Net_Link_Score) >= 49, "score 50 does not leave POOR (needs > 55)");
    rssi(-50);
    tick();                                      /* EMA 65 */
    TCHECK(!link_quality_poor_get() && g_stub.publish_count[EVT_LINK_STATE_CHANGED] == 2 &&
           g_stub.publish_payload[0] == 0 && s_slRecoveredRecs == 1,
           "recovery: EVT_LINK_STATE_CHANGED(0) + LINK_RECOVERED record");
    rssi(-78);                                   /* raw 40: between the thresholds */
    ticks(30);
    TCHECK(!link_quality_poor_get(), "score 40 does not enter POOR (needs < 40)");

    /* second POOR phase: alerted again */
    no_ap();
    ticks(10);
    TCHECK(link_quality_poor_get() && g_stub.alert_calls == 2, "a new POOR phase is alerted again");

    /* POOR edge without a session: recorded, but no alert can be sent. */
    settle();
    stub_deliver(EVT_SESSION_LOST, NULL, 0);
    settle();
    int alerts = g_stub.alert_calls, events = g_stub.publish_count[EVT_LINK_STATE_CHANGED];
    s_slPoorRecs = 0;
    no_ap();
    ticks(10);
    TCHECK(link_quality_poor_get() && g_stub.publish_count[EVT_LINK_STATE_CHANGED] == events + 1 &&
           s_slPoorRecs == 1 && g_stub.alert_calls == alerts, "POOR while offline: event + record, no alert");

    /* ---- NET_SAMPLE cadence ------------------------------------------------------------- */
    s_slSamples = 0;
    ticks(48);                                   /* 240 s while POOR */
    TCHECK(s_slSamples == 2, "POOR: one NET_SAMPLE record per 120 s (%d in 240 s)", s_slSamples);
    stub_deliver(EVT_SESSION_READY, NULL, 0);
    settle();
    s_slSamples = 0;
    ticks(48);                                   /* 240 s while GOOD */
    TCHECK(s_slSamples == 4, "GOOD: one NET_SAMPLE record per 60 s (%d in 240 s)", s_slSamples);
    TCHECK(g_stub.emit_last_argc == 4 && g_stub.emit_last_args[0] == -50 && g_stub.emit_last_args[1] >= 99,
           "NET_SAMPLE args: rssi, score, tx fails, session drops");

    /* ---- test override (command link_fault) ------------------------------------------------ */
    events = g_stub.publish_count[EVT_LINK_STATE_CHANGED];
    link_quality_test_poor_set(30);
    TCHECK(!link_quality_poor_get(), "link_fault takes effect with the next tick, not immediately");
    tick();
    TCHECK(link_quality_poor_get() && DP_REF(Net_Link_Score) == 10 &&
           g_stub.publish_count[EVT_LINK_STATE_CHANGED] == events + 1, "link_fault: forced POOR, score pinned to 10");
    ticks(4);                                    /* 25 s */
    TCHECK(link_quality_poor_get(), "link_fault: POOR for the requested time");
    ticks(2);                                    /* 35 s: expired, EMA recovers from 10 */
    TCHECK(DP_REF(Net_Link_Score) > 10, "link_fault expired: score recovers");
    ticks(3);
    TCHECK(!link_quality_poor_get() && g_stub.publish_count[EVT_LINK_STATE_CHANGED] == events + 2,
           "link_fault expired: back to GOOD through the normal hysteresis");

    return tcheck_summary("link_quality");
}
