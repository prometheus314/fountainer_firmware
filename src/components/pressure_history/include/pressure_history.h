// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once

#include "pressure_ring.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =============================================================
 * pressure_history — Firmware-Anbindung des 1-Hz-Druck-Rings
 * (Entwurf/drucksensor_datenstruktur.md §21: Historie strikt
 * getrennt vom Live-Datenpunkt Fon_Current_Pressure).
 *
 * Producer: pump_task (1-Hz-Divider im 200-ms-Zyklus). Consumer:
 * task_com_fill_history_batch (Cloud + lokaler Wartungszugang,
 * nicht-destruktiver since_seq-Cursor). Locking hier via portMUX
 * (Producer Core 1 / Consumer beliebig).
 * ============================================================= */

/* 1 Hz -> 100 s Nachtrag-Horizont (beauftragt). Bei Bedarf auf 600
 * erhoehen (= 10 min, 7,2 KB statisch) — Server-Poll muss deutlich
 * unter capacity/1 Hz Sekunden bleiben (aktuell 30 s). */
#define PRESSURE_HISTORY_CAPACITY  100u
#define PRESSURE_HISTORY_INTERVAL_MS 1000u

/* Ring statistics as carried in the history_batch body and the
 * Pressure_Hist_* datapoints: next_seq = seq of the next sample,
 * first_seq_available = oldest seq still stored (== next_seq when empty),
 * overwritten = samples evicted since boot, high_watermark = max samples
 * buffered at once, count = samples currently stored. */
typedef struct {
    uint32_t next_seq;
    uint32_t first_seq_available;
    uint32_t overwritten;
    uint32_t high_watermark;
    uint16_t count;
} pressure_history_stats_t;

void   pressure_history_init(void);

/* Ein Messzyklus-Sample (Uptime-Timestamp wird intern gestempelt). */
void   pressure_history_add(uint16_t pressure_mbar, uint16_t status);

/* Samples mit seq > since_seq kopieren (aeltestes zuerst); Stats optional. */
size_t pressure_history_read_since(uint32_t since_seq, pressure_sample_t *out,
                                   size_t max, pressure_history_stats_t *stats);

void   pressure_history_stats_get(pressure_history_stats_t *stats);

#ifdef __cplusplus
}
#endif
