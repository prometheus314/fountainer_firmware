// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/onewire_am2302.c against a simulated sensor: the
 * mock GPIO replays the AM2302 single-wire waveform on a microsecond clock
 * that the mocked ROM delay advances. Covers the decode of positive/negative
 * temperatures and the humidity, the checksum, every handshake failure phase
 * with its wiring diagnosis, the critical section balance and the pin setup.
 */
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "onewire_am2302.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "esp_rom_sys.h"

int g_mock_crit_depth;

/* ---- simulated sensor ---------------------------------------------------- */
typedef enum { SIM_OK, SIM_SILENT, SIM_STUCK_LOW, SIM_STUCK_LOW_RELEASE, SIM_PREAMBLE_HIGH,
               SIM_BIT_LOW_STUCK, SIM_BIT_HIGH_STUCK } sim_mode_t;
static struct {
    sim_mode_t eMode;
    uint8_t    aucFrame[5];
    uint64_t   ullNowUs;
    uint64_t   ullReleaseUs;      /* host released the line (start of the response) */
    bool       bHostLow, bReleased;
    int        slIdleLevel;       /* line level before the start pulse */
    uint32_t   ulStartPulseUs;
    int        slMaxCritDepth, slReadsInCrit, slReadsOutsideCrit;
    esp_err_t  eConfigRet; gpio_config_t stCfg; int slConfigs;
    int        slLogs; char acLog[160];
} sim;

/* Line level t microseconds after the host released the line. */
static int sensor_level(uint64_t t)
{
    switch (sim.eMode) {
    case SIM_SILENT:     return 1;
    case SIM_STUCK_LOW:  return t < 30 ? 1 : 0;
    case SIM_STUCK_LOW_RELEASE: return (t < 30 || t >= 30 + 5000) ? 1 : 0;   /* 5 ms low */
    case SIM_PREAMBLE_HIGH: return t < 30 ? 1 : (t < 110 ? 0 : 1);
    default: break;
    }
    if (t < 30)  return 1;                      /* sensor reaction time */
    if (t < 110) return 0;                      /* response low 80 us   */
    if (t < 190) return 1;                      /* response high 80 us  */
    t -= 190;
    for (int i = 0; i < 40; i++) {
        int bit = (sim.aucFrame[i / 8] >> (7 - (i % 8))) & 1;
        uint64_t hi = bit ? 70 : 26;
        if (sim.eMode == SIM_BIT_LOW_STUCK && i == 17) return 0;
        if (t < 50) return 0;
        t -= 50;
        if (sim.eMode == SIM_BIT_HIGH_STUCK && i == 17) return 1;
        if (t < hi) return 1;
        t -= hi;
    }
    return t < 50 ? 0 : 1;                      /* end of frame */
}

void esp_rom_delay_us(uint32_t us) { sim.ullNowUs += us; }
uint32_t esp_rom_get_cpu_ticks_per_us(void) { return 160; }

esp_err_t gpio_config(const gpio_config_t *c) { sim.slConfigs++; sim.stCfg = *c; return sim.eConfigRet; }
esp_err_t gpio_reset_pin(gpio_num_t p) { (void)p; return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t p, gpio_mode_t m) { (void)p; (void)m; return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t p, uint32_t l)
{
    (void)p;
    if (l == 0) { sim.bHostLow = true; sim.bReleased = false; sim.ullReleaseUs = sim.ullNowUs; }
    else if (sim.bHostLow) {
        sim.ulStartPulseUs = (uint32_t)(sim.ullNowUs - sim.ullReleaseUs);
        sim.bHostLow = false; sim.bReleased = true; sim.ullReleaseUs = sim.ullNowUs;
    }
    return ESP_OK;
}
int gpio_get_level(gpio_num_t p)
{
    (void)p;
    if (g_mock_crit_depth > sim.slMaxCritDepth) sim.slMaxCritDepth = g_mock_crit_depth;
    if (g_mock_crit_depth) sim.slReadsInCrit++; else sim.slReadsOutsideCrit++;
    if (sim.bHostLow) return 0;
    if (!sim.bReleased) return sim.slIdleLevel;
    return sensor_level(sim.ullNowUs - sim.ullReleaseUs);
}

void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line;
    va_list ap; va_start(ap, fmt); vsnprintf(sim.acLog, sizeof sim.acLog, fmt, ap); va_end(ap);
    sim.slLogs++;
}

static void frame(uint16_t usHum, uint16_t usTemp, bool bGoodSum)
{
    sim.aucFrame[0] = (uint8_t)(usHum >> 8);  sim.aucFrame[1] = (uint8_t)usHum;
    sim.aucFrame[2] = (uint8_t)(usTemp >> 8); sim.aucFrame[3] = (uint8_t)usTemp;
    sim.aucFrame[4] = (uint8_t)(sim.aucFrame[0] + sim.aucFrame[1] + sim.aucFrame[2] + sim.aucFrame[3] + (bGoodSum ? 0 : 1));
}
static bool read_once(sim_mode_t e, float *t, float *h)
{
    sim.eMode = e; sim.bReleased = false; sim.bHostLow = false;
    sim.slReadsInCrit = sim.slReadsOutsideCrit = 0;
    return am2302_climate_read(GPIO_NUM_4, t, h);
}
static bool near(float a, float b) { float d = a - b; return d < 0.001f && d > -0.001f; }

int main(void)
{
    float t = -99.0f, h = -99.0f;
    sim.slIdleLevel = 1;

    /* ---- pin setup -------------------------------------------------------- */
    TCHECK(am2302_init(GPIO_NUM_4) && sim.stCfg.pin_bit_mask == (1ULL << 4) &&
           sim.stCfg.mode == GPIO_MODE_INPUT_OUTPUT_OD && sim.stCfg.pull_up_en == GPIO_PULLUP_ENABLE,
           "init: open-drain with pull-up on the pin");
    sim.eConfigRet = ESP_FAIL;
    TCHECK(!am2302_init(GPIO_NUM_4), "init: gpio_config error reported");
    sim.eConfigRet = ESP_OK;

    /* ---- good frames ------------------------------------------------------ */
    frame(652, 351, true);                      /* 65.2 %, 35.1 C */
    TCHECK(read_once(SIM_OK, &t, &h) && near(t, 35.1f) && near(h, 65.2f), "65.2 %% / 35.1 C decoded (%.1f / %.1f)", h, t);
    TCHECK(sim.ulStartPulseUs >= 1000, "start pulse >= 1 ms (%u us)", (unsigned)sim.ulStartPulseUs);
    TCHECK(g_mock_crit_depth == 0 && sim.slMaxCritDepth == 1, "critical section entered once and left again");
    TCHECK(am2302_last_fail_phase_get() == 0 && am2302_last_idle_level_get() == 1, "diagnosis: phase 0, idle 1");

    frame(1000, 0x8000 | 101, true);            /* 100.0 %, -10.1 C */
    TCHECK(read_once(SIM_OK, &t, &h) && near(t, -10.1f) && near(h, 100.0f), "negative temperature: -10.1 C (%.1f)", t);
    frame(0, 0, true);
    TCHECK(read_once(SIM_OK, &t, &h) && t == 0.0f && h == 0.0f, "all-zero frame: 0 C / 0 %%");
    frame(0xFFFF & 999, 0x7FFF & 800, true);
    TCHECK(read_once(SIM_OK, &t, &h) && near(t, 80.0f) && near(h, 99.9f), "80.0 C / 99.9 %%");
    frame(0x0155, 0x80AA, true);                /* alternating bit patterns */
    TCHECK(read_once(SIM_OK, &t, &h) && near(h, 34.1f) && near(t, -17.0f), "bit pattern 0x0155/0x80AA (%.1f / %.1f)", h, t);

    /* ---- checksum --------------------------------------------------------- */
    t = 1.0f; h = 2.0f;
    frame(652, 351, false);
    TCHECK(!read_once(SIM_OK, &t, &h) && t == 1.0f && h == 2.0f, "checksum error: false, outputs untouched");
    TCHECK(strstr(sim.acLog, "checksum") != NULL, "checksum error logged: %s", sim.acLog);
    frame(0x01FF, 0x0001, true);                /* sum 0x101 -> checksum 0x01 (8-bit wrap) */
    TCHECK(read_once(SIM_OK, &t, &h) && near(h, 51.1f), "checksum wraps at 8 bit");

    /* ---- NULL outputs ----------------------------------------------------- */
    TCHECK(!am2302_climate_read(GPIO_NUM_4, NULL, &h) && !am2302_climate_read(GPIO_NUM_4, &t, NULL), "NULL outputs refused");

    /* ---- failure phases --------------------------------------------------- */
    frame(652, 351, true);
    uint64_t t0 = sim.ullNowUs;
    TCHECK(!read_once(SIM_SILENT, &t, &h) && am2302_last_fail_phase_get() == 1 && g_mock_crit_depth == 0,
           "no response: phase 1, critical section left");
    TCHECK(sim.ullNowUs - t0 < 2000 + 400, "no response: gives up within ~200 us after the start pulse (%llu us)",
           (unsigned long long)(sim.ullNowUs - t0));

    TCHECK(!read_once(SIM_STUCK_LOW, &t, &h) && am2302_last_fail_phase_get() == 2 && g_mock_crit_depth == 0,
           "line stuck low: phase 2");
    TCHECK(am2302_last_low_extra_us_get() == 20000, "stuck low: extra-low time capped at 20 ms");
    TCHECK(sim.slReadsOutsideCrit > 100, "stuck-low post-mortem runs OUTSIDE the critical section");

    TCHECK(!read_once(SIM_STUCK_LOW_RELEASE, &t, &h) && am2302_last_fail_phase_get() == 2, "5 ms low: phase 2");
    TCHECK(am2302_last_low_extra_us_get() > 4000 && am2302_last_low_extra_us_get() < 5000,
           "5 ms low: extra-low time measured (%u us)", (unsigned)am2302_last_low_extra_us_get());

    TCHECK(!read_once(SIM_PREAMBLE_HIGH, &t, &h) && am2302_last_fail_phase_get() == 3 && g_mock_crit_depth == 0,
           "preamble stuck high: phase 3");
    TCHECK(!read_once(SIM_BIT_LOW_STUCK, &t, &h) && am2302_last_fail_phase_get() == 4 && g_mock_crit_depth == 0,
           "bit stuck low mid-frame: phase 4");
    TCHECK(!read_once(SIM_BIT_HIGH_STUCK, &t, &h) && am2302_last_fail_phase_get() == 4 && g_mock_crit_depth == 0,
           "bit stuck high mid-frame: phase 4");
    TCHECK(strstr(sim.acLog, "phase 4") != NULL, "timeout logged with the phase: %s", sim.acLog);

    sim.slIdleLevel = 0;
    TCHECK(!read_once(SIM_SILENT, &t, &h) && am2302_last_idle_level_get() == 0, "idle level 0 recorded (short / no pull-up)");
    sim.slIdleLevel = 1;

    /* a good read after failures clears the phase */
    TCHECK(read_once(SIM_OK, &t, &h) && am2302_last_fail_phase_get() == 0 && near(t, 35.1f), "recovers after failures");
    return tcheck_summary("onewire_am2302");
}
