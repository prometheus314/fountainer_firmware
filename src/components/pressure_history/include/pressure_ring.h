// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =============================================================
 * pressure_ring — fester Ringbuffer fuer 1-Hz-Druck-Samples
 * (Entwurf/drucksensor_datenstruktur.md). Vollstaendig generisch:
 * kein ESP-IDF, kein FreeRTOS, kein Heap; Synchronisation ist
 * Sache des Aufrufers.
 *
 * Abweichung vom Entwurf (§11/§25), mit dem User abgestimmt:
 * DROP_OLDEST statt Push-Fail — die Konsumenten (Cloud + lokaler
 * Wartungszugang) lesen nicht-destruktiv per since_seq-Cursor und
 * "entleeren" den Ring nie. Verlust ist NIE still: die Sequenz-
 * nummern bleiben lueckenlos vergeben, `overwritten` zaehlt jede
 * Verdraengung und first_seq_available macht die Luecke explizit.
 * ============================================================= */

typedef struct {
    uint32_t sequence;       /* monoton pro Boot, Start 1                 */
    uint32_t timestamp_ms;   /* Uptime in ms                              */
    uint16_t pressure_mbar;  /* bar * 1000, geklemmt auf 0..65535         */
    uint16_t status;         /* PRESSURE_STATUS_*-Bits                    */
} pressure_sample_t;

#define PRESSURE_STATUS_VALID         0x0001u
#define PRESSURE_STATUS_SENSOR_ERROR  0x0002u
#define PRESSURE_STATUS_OUT_OF_RANGE  0x0004u
#define PRESSURE_STATUS_STALE         0x0010u  /* Wert = letzter Gutwert   */
#define PRESSURE_STATUS_MANUAL        0x0020u  /* Fon_Pressure_Manual aktiv */

typedef struct {
    pressure_sample_t *samples;
    uint16_t capacity;
    uint16_t head;           /* Schreibindex des naechsten Samples        */
    uint16_t count;
    uint32_t next_seq;       /* Seq des NAECHSTEN Samples (Start 1)       */
    uint32_t overwritten;    /* verdraengte Samples seit Init             */
    uint32_t high_watermark; /* max. gleichzeitig gepufferte Samples      */
} pressure_ring_t;

void     pressure_ring_init(pressure_ring_t *ring, pressure_sample_t *storage,
                            uint16_t capacity);

/* Schreibt ein Sample (DROP_OLDEST bei vollem Ring). Liefert die Seq. */
uint32_t pressure_ring_push(pressure_ring_t *ring, uint16_t pressure_mbar,
                            uint16_t status, uint32_t timestamp_ms);

/* Nicht-destruktives Lesen aller Samples mit seq > since_seq (aeltestes
 * zuerst, max. `max` Stueck). Seqs sind lueckenlos -> O(1)-Positionierung. */
size_t   pressure_ring_read_since(const pressure_ring_t *ring,
                                  uint32_t since_seq,
                                  pressure_sample_t *out, size_t max);

uint16_t pressure_ring_count(const pressure_ring_t *ring);
uint32_t pressure_ring_next_seq(const pressure_ring_t *ring);
uint32_t pressure_ring_first_seq(const pressure_ring_t *ring);  /* == next bei leer */
uint32_t pressure_ring_overwritten(const pressure_ring_t *ring);
uint32_t pressure_ring_high_watermark(const pressure_ring_t *ring);

#ifdef __cplusplus
}
#endif
