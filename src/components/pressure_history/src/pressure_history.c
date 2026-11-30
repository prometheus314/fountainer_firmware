// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "pressure_history.h"

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"

/* Module overview — pressure_history.c
 *
 * Firmware binding of the pure pressure_ring (1-Hz pressure samples, 100 s
 * horizon): adds the static storage, the uptime timestamp and a portMUX
 * spinlock. Producer: pump_task_cycle (1-Hz divider, src/device/pump_task.c).
 * Consumers: task_com_fill_history_batch (history_read/history_batch, cloud
 * and local maintenance session) and main_monitor_cycle (Pressure_Hist_*
 * diagnostic datapoints). See docs/design/pressure_sensor_data_structure.md.
 */

/* Static sample storage (100 x 12 B) and the ring bookkeeping over it. */
static pressure_sample_t s_astSamples[PRESSURE_HISTORY_CAPACITY];
static pressure_ring_t   s_stRing;

/* Producer (pump_task, core 1) and consumer (task_com/httpd worker) run
 * on different cores -> short portMUX lock as for the log ring. */
static portMUX_TYPE s_xLock = portMUX_INITIALIZER_UNLOCKED;

/* pressure_history_init — bind the ring to the static storage; call once early in boot.
 *
 * Called by: main_init (src/main/main.c), before any task runs
 * Calls: pressure_ring_init
 */
void pressure_history_init(void)
{
    pressure_ring_init(&s_stRing, s_astSamples, PRESSURE_HISTORY_CAPACITY);
}

/* pressure_history_add — store one sample (mbar + PRESSURE_STATUS_* bits) stamped with uptime ms.
 *
 * DROP_OLDEST when full; the ring assigns the sequence number. Short
 * spinlock section; runs in the pump task (Core 1) every second — also on
 * sensor error (status then carries SENSOR_ERROR/STALE).
 * Called by: pump_task_cycle (src/device/pump_task.c), 1-Hz divider
 * Calls: esp_timer_get_time, pressure_ring_push
 * Related: pressure_history_read_since (consumer), DP Fon_Current_Pressure (live value,
 *          deliberately separate from this history)
 */
void pressure_history_add(uint16_t usMbar, uint16_t usStatus)
{
    uint32_t ulNowMs = (uint32_t)(esp_timer_get_time() / 1000ULL);
    portENTER_CRITICAL(&s_xLock);
    pressure_ring_push(&s_stRing, usMbar, usStatus, ulNowMs);
    portEXIT_CRITICAL(&s_xLock);
}

/* stats_fill_locked — copy ring counters into a stats struct; caller holds s_xLock.
 *
 * Called by: pressure_history_read_since, pressure_history_stats_get
 * Calls: pressure_ring_next_seq/first_seq/overwritten/high_watermark/count
 * Related: history_batch fields next_seq/first_seq_available/overwritten/high_watermark,
 *          DPs Pressure_Hist_Next_Seq/_Overwritten/_Highwater
 */
static void stats_fill_locked(pressure_history_stats_t *pstStats)
{
    pstStats->next_seq            = pressure_ring_next_seq(&s_stRing);
    pstStats->first_seq_available = pressure_ring_first_seq(&s_stRing);
    pstStats->overwritten         = pressure_ring_overwritten(&s_stRing);
    pstStats->high_watermark      = pressure_ring_high_watermark(&s_stRing);
    pstStats->count               = pressure_ring_count(&s_stRing);
}

/* pressure_history_read_since — non-destructive cursor read: samples with seq > ulSinceSeq.
 *
 * Copies up to szMax samples (oldest first) and, optionally, a consistent
 * stats snapshot taken under the same lock. The copy (<= 120 x 12 B) runs
 * inside the spinlock section. The ring is never drained — every consumer
 * keeps its own cursor (server device state).
 * Called by: task_com_fill_history_batch (network/task_com.c)
 * Calls: pressure_ring_read_since, stats_fill_locked
 */
size_t pressure_history_read_since(uint32_t ulSinceSeq, pressure_sample_t *pstOut,
                                   size_t szMax, pressure_history_stats_t *pstStats)
{
    portENTER_CRITICAL(&s_xLock);
    size_t szN = pressure_ring_read_since(&s_stRing, ulSinceSeq, pstOut, szMax);
    if (pstStats) stats_fill_locked(pstStats);
    portEXIT_CRITICAL(&s_xLock);
    return szN;
}

/* pressure_history_stats_get — stats snapshot only (no samples). NULL-safe.
 *
 * Called by: main_monitor_cycle (DPs Pressure_Hist_*), task_com_fill_history_batch
 *            (fallback when the sample scratch buffer could not be allocated)
 * Calls: stats_fill_locked under s_xLock
 */
void pressure_history_stats_get(pressure_history_stats_t *pstStats)
{
    if (!pstStats) return;
    portENTER_CRITICAL(&s_xLock);
    stats_fill_locked(pstStats);
    portEXIT_CRITICAL(&s_xLock);
}
