// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/task_measure.c (slow sensors) with the real
 * datapoint store and the real data_store: chip temperature mirror, climate
 * poll on the first cycle and then every 60 s (tick based, across a tick
 * counter wrap), miss counter with exactly one fault record after three
 * misses and one recovery record, values kept on a failed read, the
 * stuck-low post-mortem record and the one-shot test hang.
 */
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "task_measure.h"
#include "hal.h"
#include "onewire_am2302.h"
#include "data_store.h"
#include "datapoints.h"
#include "logging.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 1000000;

static struct {
    TickType_t xTick;
    bool bTempOk; float flChip;
    bool bDhtOk; float flT, flH; int slDhtReads; gpio_num_t eDhtPin;
    uint8_t ucPhase, ucIdle; uint32_t ulExtra;
    int slDelays; TickType_t xLastDelay;
    int slFail, slScan; uint8_t ucFailLvl; int32_t aFail[2], aScan[2];
    char acLog[200];
} m;

static const hal_pins_t s_stPins = { .eDht = GPIO_NUM_4 };
const hal_pins_t *hal_pins(void) { return &s_stPins; }
bool hal_internal_temp_read(float *p) { if (m.bTempOk) *p = m.flChip; return m.bTempOk; }
bool am2302_climate_read(gpio_num_t pin, float *t, float *h)
{
    m.slDhtReads++; m.eDhtPin = pin;
    if (!m.bDhtOk) return false;
    *t = m.flT; *h = m.flH;
    return true;
}
uint8_t  am2302_last_fail_phase_get(void)   { return m.ucPhase; }
uint8_t  am2302_last_idle_level_get(void)   { return m.ucIdle; }
uint32_t am2302_last_low_extra_us_get(void) { return m.ulExtra; }

TickType_t xTaskGetTickCount(void) { return m.xTick; }
void vTaskDelay(TickType_t t) { m.slDelays++; m.xLastDelay = t; }
BaseType_t xTaskCreate(TaskFunction_t f, const char *n, uint32_t s, void *a, UBaseType_t p, TaskHandle_t *h)
{ (void)f; (void)n; (void)s; (void)a; (void)p; (void)h; return pdPASS; }

bool logging_is_enabled_fast(log_level_t l) { (void)l; return true; }
bool logging_emit(log_level_t l, uint8_t mod, uint16_t ev, const int32_t *args, uint8_t argc, const char *txt)
{
    (void)mod; (void)txt;
    if (ev == LOG_EVT_CLIMATE_FAIL) { m.slFail++; m.ucFailLvl = (uint8_t)l; for (int i = 0; i < 2 && i < argc; i++) m.aFail[i] = args[i]; }
    if (ev == LOG_EVT_DHT_SCAN)     { m.slScan++; for (int i = 0; i < 2 && i < argc; i++) m.aScan[i] = args[i]; }
    return true;
}
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line;
    va_list ap; va_start(ap, fmt); vsnprintf(m.acLog, sizeof m.acLog, fmt, ap); va_end(ap);
}

/* One 5-s cycle (500 ticks of 10 ms). */
static void cycle(void) { m.xTick += 5000 / portTICK_PERIOD_MS; measure_task_cycle(NULL); }
static float ds(data_key_t k) { float f = -99.0f; data_store_float_get(k, &f); return f; }

int main(void)
{
    dp_init(NULL);
    data_store_init();
    m.xTick = 0xFFFFFFFFu - 3000u;             /* tick counter wraps during the test */
    m.bTempOk = true; m.flChip = 41.5f;
    m.bDhtOk = true; m.flT = 21.3f; m.flH = 55.5f;

    TCHECK(measure_task_start(NULL) == ESP_OK, "task start hook");
    TCHECK(measure_task_cycle(NULL) == ESP_OK, "cycle returns ESP_OK");
    TCHECK(m.slDhtReads == 1 && m.eDhtPin == GPIO_NUM_4, "first cycle polls the climate sensor on the DHT pin");
    TCHECK(DP_REF(System_Temperature) == 41.5f && fabsf(ds(DATA_ESP_INTERNAL_TEMP) - 41.5f) < 1e-4f,
           "chip temperature -> System_Temperature + data_store");
    TCHECK(DP_REF(Ambient_Temperature) == 21.3f && DP_REF(Ambient_Humidity) == 55.5f, "climate -> Ambient_* datapoints");
    TCHECK(fabsf(ds(DATA_TEMPERATURE) - 21.3f) < 1e-4f && fabsf(ds(DATA_HUMIDITY) - 55.5f) < 1e-4f, "climate -> data_store");
    TCHECK(strstr(m.acLog, "21.3 C") && strstr(m.acLog, "41.5 C"), "console dump shows the values: %s", m.acLog);

    /* 60-s sub-period: 11 further cycles without, the 12th with a poll */
    for (int i = 0; i < 11; i++) cycle();
    TCHECK(m.slDhtReads == 1, "no climate poll within 55 s (%d reads)", m.slDhtReads);
    cycle();
    TCHECK(m.slDhtReads == 2, "climate poll after 60 s (tick counter wrapped meanwhile)");

    /* chip sensor failing: datapoint keeps the last value */
    m.bTempOk = false;
    cycle();
    TCHECK(DP_REF(System_Temperature) == 41.5f, "chip read failed: System_Temperature unchanged");
    m.bTempOk = true; m.flChip = 43.0f;
    cycle();
    TCHECK(DP_REF(System_Temperature) == 43.0f, "chip read ok again: updated");

    /* climate failures: values kept, ONE fault record at the third miss */
    m.bDhtOk = false; m.ucPhase = 1; m.ucIdle = 1;
    int r0 = m.slDhtReads;
    for (int i = 0; i < 12 * 2; i++) cycle();   /* two 60-s periods: misses 1 and 2 */
    TCHECK(m.slDhtReads == r0 + 2 && m.slFail == 0, "two misses: no fault record yet");
    TCHECK(DP_REF(Ambient_Temperature) == 21.3f && DP_REF(Ambient_Humidity) == 55.5f, "misses keep the last climate values");
    for (int i = 0; i < 12; i++) cycle();       /* miss 3 */
    TCHECK(m.slFail == 1 && m.ucFailLvl == LOG_LEVEL_WARN && m.aFail[0] == 3, "third miss: one WARN record, count 3");
    TCHECK(m.aFail[1] == (int32_t)((4u << 8) | (1u << 16) | (1u << 24)),
           "record carries pin 4, phase 1, idle 1 (0x%08x)", (unsigned)m.aFail[1]);
    TCHECK(m.slScan == 0, "no stuck-low record for a phase-1 failure");
    for (int i = 0; i < 12 * 3; i++) cycle();   /* misses 4..6 */
    TCHECK(m.slFail == 1, "further misses do not repeat the record");
    TCHECK(strstr(m.acLog, "Sensoren") != NULL, "cycle still completes with a dead sensor");

    /* recovery: one INFO record with the miss count, counter restarts */
    m.bDhtOk = true; m.flT = -3.5f; m.flH = 80.0f;
    for (int i = 0; i < 12; i++) cycle();
    TCHECK(m.slFail == 2 && m.ucFailLvl == LOG_LEVEL_INFO && m.aFail[0] == 6 && (m.aFail[1] & 1) == 1,
           "recovery record after 6 misses");
    TCHECK(DP_REF(Ambient_Temperature) == -3.5f && fabsf(ds(DATA_TEMPERATURE) + 3.5f) < 1e-4f, "negative temperature mirrored");
    for (int i = 0; i < 12; i++) cycle();
    TCHECK(m.slFail == 2, "healthy sensor: no further records");

    /* stuck-low failure (phase 2): post-mortem record with the extra time */
    m.bDhtOk = false; m.ucPhase = 2; m.ucIdle = 0; m.ulExtra = 12340;
    for (int i = 0; i < 12 * 3; i++) cycle();
    TCHECK(m.slFail == 3 && m.slScan == 1 && m.aScan[0] == 0xFE && m.aScan[1] == 12340,
           "phase 2 at the third miss: stuck-low record with %d us", (int)m.aScan[1]);
    TCHECK(m.aFail[1] == (int32_t)((4u << 8) | (2u << 16)), "fault record: phase 2, idle 0");

    /* miss counter saturates at 255 (no wrap back to a new 'third miss') */
    for (int i = 0; i < 12 * 260; i++) cycle();
    TCHECK(m.slFail == 3 && m.slScan == 1, "counter saturates: no second fault record after 263 misses");

    /* test hang: one-shot, consumed by exactly one cycle */
    task_measure_test_block_set(20);
    cycle();
    TCHECK(m.slDelays == 1 && m.xLastDelay == pdMS_TO_TICKS(20000), "test block: one 20-s delay");
    cycle();
    TCHECK(m.slDelays == 1, "test block is one-shot");

    /* restart hook re-arms the immediate climate poll */
    r0 = m.slDhtReads;
    measure_task_start(NULL);
    measure_task_cycle(NULL);
    TCHECK(m.slDhtReads == r0 + 1, "after a task restart the first cycle polls again");
    TCHECK(measure_task_stop(NULL) == ESP_OK, "task stop hook");
    return tcheck_summary("task_measure");
}
