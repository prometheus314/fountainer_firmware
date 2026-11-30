// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/hal.c against simulated drivers (ADS1115 on the
 * mock I2C bus, LEDC, GPIO, chip temperature sensor): pin map selection by
 * hardware revision and its pinning in hal_setup, the bring-up sequence and
 * its fatal/non-fatal errors, the ADC burst (trimmed mean, degraded bursts,
 * conversion timeout, noise figure, rate-limited error log), the voltage
 * divider, the pressure curve with runtime calibration, and the relay
 * (duty, commanded state, driver errors).
 *
 * The pin map is pinned for the rest of the process by hal_setup, so the
 * runner starts this test twice: without argument (devkit, HW1) and with
 * "hw2" (24-V board).
 */
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "hal.h"
#include "status_led.h"
#include "factory_config.h"
#include "debug.h"
#include "freertos/FreeRTOS.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/temperature_sensor.h"
#include "esp_cpu.h"
#include "esp_pm.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "soc/gpio_reg.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 1000000;

/* ---- board identity -------------------------------------------------------- */
static factory_config_t s_stFc;
const factory_config_t *factory_config_get(void) { return &s_stFc; }

/* ---- simulated ADS1115 ------------------------------------------------------ */
static struct {
    int16_t  aslConv[16];        /* results of the next conversions          */
    bool     abFail[16];         /* conversion n: start transaction fails    */
    int      slConvIdx;          /* conversions started so far               */
    int      slReadyAfter;       /* config polls until the ready bit is set  */
    int      slPolls;
    bool     bNeverReady;
    uint8_t  aucCfg[3];
    esp_err_t eBusRet, eAddRet;
    int      slProbes; uint16_t usProbeHit;
    i2c_master_bus_config_t stBusCfg; i2c_device_config_t stDevCfg;
} adc;

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *c, i2c_master_bus_handle_t *h)
{ adc.stBusCfg = *c; *h = (i2c_master_bus_handle_t)&adc; return adc.eBusRet; }
esp_err_t i2c_master_probe(i2c_master_bus_handle_t h, uint16_t a, int to)
{ (void)h; (void)to; adc.slProbes++; return a == adc.usProbeHit ? ESP_OK : ESP_ERR_NOT_FOUND; }
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t b, const i2c_device_config_t *c, i2c_master_dev_handle_t *h)
{ (void)b; adc.stDevCfg = *c; *h = (i2c_master_dev_handle_t)&adc; return adc.eAddRet; }
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t h, const uint8_t *d, size_t n, int to)
{
    (void)h; (void)to;
    if (n == 3) memcpy(adc.aucCfg, d, 3);
    int i = adc.slConvIdx++;
    adc.slPolls = 0;
    return (i < 16 && adc.abFail[i]) ? ESP_FAIL : ESP_OK;
}
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t h, const uint8_t *tx, size_t ntx,
                                      uint8_t *rx, size_t nrx, int to)
{
    (void)h; (void)ntx; (void)nrx; (void)to;
    if (tx[0] == 0x01) {                        /* config register: ready bit */
        adc.slPolls++;
        rx[0] = (!adc.bNeverReady && adc.slPolls > adc.slReadyAfter) ? 0x80 : 0x00; rx[1] = 0;
    } else {                                    /* conversion register */
        int16_t v = adc.aslConv[(adc.slConvIdx - 1) & 15];
        rx[0] = (uint8_t)((uint16_t)v >> 8); rx[1] = (uint8_t)v;
    }
    return ESP_OK;
}
/* Next burst: four conversion results, optional failures. */
static void burst(int16_t a, int16_t b, int16_t c, int16_t d, int failmask)
{
    adc.slConvIdx = 0;
    adc.aslConv[0] = a; adc.aslConv[1] = b; adc.aslConv[2] = c; adc.aslConv[3] = d;
    for (int i = 0; i < 4; i++) adc.abFail[i] = (failmask >> i) & 1;
}

/* ---- LEDC / relay ------------------------------------------------------------ */
static struct { esp_err_t eTimerRet, eChanRet, eSetRet, eUpdRet; uint32_t ulDuty, ulApplied; int slUpdates;
                ledc_channel_config_t stCh; ledc_timer_config_t stTm; } led;
esp_err_t ledc_timer_config(const ledc_timer_config_t *c) { led.stTm = *c; return led.eTimerRet; }
esp_err_t ledc_channel_config(const ledc_channel_config_t *c) { led.stCh = *c; led.ulApplied = c->duty; return led.eChanRet; }
esp_err_t ledc_set_duty(int m, int ch, uint32_t d) { (void)m; (void)ch; if (led.eSetRet == ESP_OK) led.ulDuty = d; return led.eSetRet; }
esp_err_t ledc_update_duty(int m, int ch) { (void)m; (void)ch; if (led.eUpdRet == ESP_OK) { led.ulApplied = led.ulDuty; led.slUpdates++; } return led.eUpdRet; }

/* ---- chip temperature ------------------------------------------------------- */
static struct { esp_err_t eInstRet, eReadRet; float flC; } ts;
esp_err_t temperature_sensor_install(const temperature_sensor_config_t *c, temperature_sensor_handle_t *h)
{ (void)c; if (ts.eInstRet == ESP_OK) *h = (temperature_sensor_handle_t)&ts; return ts.eInstRet; }
esp_err_t temperature_sensor_enable(temperature_sensor_handle_t h) { (void)h; return ESP_OK; }
esp_err_t temperature_sensor_get_celsius(temperature_sensor_handle_t h, float *p) { (void)h; if (ts.eReadRet == ESP_OK) *p = ts.flC; return ts.eReadRet; }

/* ---- GPIO recorder ----------------------------------------------------------- */
static int  s_aslLevel[49]; static bool s_abOut[49]; static int s_aslResets[49];
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
esp_err_t gpio_reset_pin(gpio_num_t p) { s_aslResets[p]++; s_abOut[p] = false; return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t p, gpio_mode_t m) { s_abOut[p] = (m == GPIO_MODE_OUTPUT); return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t p, uint32_t l) { s_aslLevel[p] = (int)l; return ESP_OK; }
int gpio_get_level(gpio_num_t p) { return s_aslLevel[p]; }

/* ---- WS2812 blanking: register writes, cycle counter, PM lock ---------------- */
static struct { int slSet, slClr, slSetBank1; uint32_t ulLastMask; int slMaxCrit; uint32_t ulCycles;
                int slLockAcq, slLockRel, slLockDel; } rgb;
void mock_reg_write(uint32_t reg, uint32_t val)
{
    if (g_mock_crit_depth > rgb.slMaxCrit) rgb.slMaxCrit = g_mock_crit_depth;
    rgb.ulLastMask = val;
    if (reg == GPIO_OUT_W1TS_REG || reg == GPIO_OUT1_W1TS_REG) rgb.slSet++; else rgb.slClr++;
    if (reg == GPIO_OUT1_W1TS_REG) rgb.slSetBank1++;
}
uint32_t esp_cpu_get_cycle_count(void) { return rgb.ulCycles += 16; }
void esp_rom_delay_us(uint32_t us) { g_mock_time_us += us; }
uint32_t esp_rom_get_cpu_ticks_per_us(void) { return 160; }
esp_err_t esp_pm_configure(const void *c) { (void)c; return ESP_OK; }
esp_err_t esp_pm_lock_create(esp_pm_lock_type_t t, int a, const char *n, esp_pm_lock_handle_t *h)
{ (void)t; (void)a; (void)n; *h = (esp_pm_lock_handle_t)&rgb; return ESP_OK; }
esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t h) { (void)h; rgb.slLockAcq++; return ESP_OK; }
esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t h) { (void)h; rgb.slLockRel++; return ESP_OK; }
esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t h)  { (void)h; rgb.slLockDel++; return ESP_OK; }

/* ---- status LED + logging ----------------------------------------------------- */
static struct { int slInit, slRelayCalls; bool bRelay; } sl;
bool status_led_init(void) { sl.slInit++; return true; }
void status_led_comm_active(bool b) { (void)b; }
void status_led_relay_active(bool b) { sl.slRelayCalls++; sl.bRelay = b; }

static struct { int slCalls, slAdsErr, slRelayLogs; char acLast[200]; } lg;
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line;
    va_list ap; va_start(ap, fmt); vsnprintf(lg.acLast, sizeof lg.acLast, fmt, ap); va_end(ap);
    lg.slCalls++;
    if (strstr(lg.acLast, "ADS1115 read error")) lg.slAdsErr++;
    if (strstr(lg.acLast, "relay_set")) lg.slRelayLogs++;
}

static bool near(float a, float b, float eps) { return fabsf(a - b) < eps; }

/* ---- shared checks: ADC burst, pressure curve, relay, chip temperature ------- */
static void test_adc_burst(float flVdiv)
{
    uint32_t mv = 0; float bar = 0;
    /* raw 20000 = 2.5 V at the ADC pin (LSB 125 uV) */
    burst(20000, 20000, 20000, 20000, 0);
    TCHECK(hal_pressure_read(&mv, &bar) && mv == (uint32_t)lroundf(2500.0f / flVdiv),
           "2.5 V at the ADC -> %u mV at the sensor (divider %.2f)", (unsigned)mv, flVdiv);
    TCHECK(adc.aucCfg[0] == 0x01 && adc.aucCfg[1] == 0xC3 && adc.aucCfg[2] == 0xA3,
           "config: single shot, AIN0, +-4.096 V, 250 SPS");
    TCHECK(adc.slConvIdx == 4 && hal_pressure_noise_mv_get() == 0, "4 conversions per burst, noise 0 for equal samples");

    /* trimmed mean: min and max dropped, middle two averaged */
    burst(8000, 8080, 7920, 30000, 0);
    hal_pressure_read(&mv, NULL);
    TCHECK(mv == (uint32_t)lroundf(8040.0f * 0.125f / flVdiv), "spike 30000 dropped: mean of 8000/8080 (%u mV)", (unsigned)mv);
    TCHECK(hal_pressure_noise_mv_get() == (uint32_t)(22080.0f * 0.125f / flVdiv + 0.5f),
           "noise = max-min in sensor mV (%u)", (unsigned)hal_pressure_noise_mv_get());

    /* degraded bursts */
    burst(8000, 9000, 10000, 0, 0x8);
    hal_pressure_read(&mv, NULL);
    TCHECK(mv == (uint32_t)lroundf(9000.0f * 0.125f / flVdiv), "3 good samples: plain average (%u mV)", (unsigned)mv);
    burst(0, 8000, 0, 8800, 0x5);
    hal_pressure_read(&mv, NULL);
    TCHECK(mv == (uint32_t)lroundf(8400.0f * 0.125f / flVdiv), "2 good samples: plain average (%u mV)", (unsigned)mv);
    uint32_t ulNoise = hal_pressure_noise_mv_get();
    mv = 4711; bar = 47.11f;
    burst(8000, 0, 0, 0, 0xE);
    TCHECK(!hal_pressure_read(&mv, &bar) && mv == 4711 && bar == 47.11f, "1 good sample: failure, outputs untouched");
    TCHECK(hal_pressure_noise_mv_get() == ulNoise, "failed burst keeps the last noise figure");

    /* conversion never ready: bounded polling, failure */
    adc.bNeverReady = true;
    burst(8000, 8000, 8000, 8000, 0);
    TCHECK(!hal_pressure_read(&mv, &bar) && adc.slPolls == 14, "ready bit never set: 14 polls per conversion, failure");
    adc.bNeverReady = false;
    adc.slReadyAfter = 9;
    burst(8000, 8000, 8000, 8000, 0);
    TCHECK(hal_pressure_read(&mv, &bar), "slow conversion (ready at the 10th poll) still accepted");
    adc.slReadyAfter = 0;

    /* negative reading clamps to 0 mV */
    burst(-200, -200, -200, -200, 0);
    TCHECK(hal_pressure_read(&mv, &bar) && mv == 0 && bar == 0.0f, "negative ADC reading -> 0 mV, 0 bar");
    /* extremes of the ADC range */
    burst(32767, 32767, 32767, 32767, 0);
    TCHECK(hal_pressure_read(&mv, NULL) && mv == (uint32_t)lroundf(4095.875f / flVdiv), "full scale 32767 -> %u mV", (unsigned)mv);
    burst(-32768, -32768, -32768, -32768, 0);
    TCHECK(hal_pressure_read(&mv, NULL) && mv == 0, "negative full scale -> 0 mV");
    burst(32767, 32767, -32768, -32768, 0);
    TCHECK(hal_pressure_read(&mv, NULL) && mv == 0, "min/max at both rails: middle pair averages without overflow (%u mV)", (unsigned)mv);

    /* either output may be NULL */
    burst(20000, 20000, 20000, 20000, 0);
    TCHECK(hal_pressure_read(NULL, NULL), "both outputs NULL accepted");
    burst(20000, 20000, 20000, 20000, 0);
    bar = 0.0f;
    TCHECK(hal_pressure_read(NULL, &bar) && bar > 0.0f, "mV output NULL accepted, bar still delivered");
}

static void test_error_log_rate(void)
{
    int n0 = lg.slAdsErr;
    for (int i = 0; i < 20; i++) { burst(0, 0, 0, 0, 0xF); hal_pressure_read(NULL, NULL); g_mock_time_us += 200000; }
    TCHECK(lg.slAdsErr - n0 <= 1, "20 failures in 4 s: at most one error line (%d)", lg.slAdsErr - n0);
    g_mock_time_us += 61000000;
    burst(0, 0, 0, 0, 0xF); hal_pressure_read(NULL, NULL);
    TCHECK(lg.slAdsErr - n0 >= 1 && strstr(lg.acLast, "total"), "after a minute the next failure logs the total: %s", lg.acLast);
    int n1 = lg.slAdsErr;
    burst(0, 0, 0, 0, 0xF); hal_pressure_read(NULL, NULL);
    TCHECK(lg.slAdsErr == n1, "and is quiet again");
}

/* raw ADC value that yields ulMv at the SENSOR for the given divider */
static int16_t raw_for_mv(float flMv, float flVdiv) { return (int16_t)lroundf(flMv * flVdiv / 0.125f); }

static void test_pressure_curve(float flVdiv)
{
    uint32_t mv; float bar;
    const float flRange = 500.0f * 0.0689476f;  /* default: 500 PSI */
#define READ(mV) do { int16_t r = raw_for_mv((mV), flVdiv); burst(r, r, r, r, 0); hal_pressure_read(&mv, &bar); } while (0)
    READ(500.0f);
    TCHECK(near(bar, 0.0f, 0.02f), "0.5 V -> 0 bar (%.3f)", bar);
    READ(2500.0f);
    TCHECK(near(bar, flRange / 2.0f, 0.02f), "2.5 V -> half range %.2f bar (%.3f)", flRange / 2.0f, bar);
    if (flVdiv < 1.0f) {
        READ(4500.0f);
        TCHECK(near(bar, flRange, 0.02f), "4.5 V -> full range %.2f bar (%.3f)", flRange, bar);
    } else {
        /* Without a divider the ADC input range (4.096 V) ends below the
         * sensor's 4.5 V: 4.0 V is the highest value checked here. */
        READ(4000.0f);
        TCHECK(near(bar, flRange * 3.5f / 4.0f, 0.02f), "4.0 V -> 7/8 of the range (%.3f)", bar);
    }
    READ(300.0f);
    TCHECK(bar == 0.0f, "below 0.5 V clamps to 0 bar");
    if (flVdiv < 1.0f) {                        /* only reachable behind the divider */
        READ(5000.0f);
        TCHECK(near(bar, flRange, 1e-3f), "above 4.5 V clamps to the range (%.3f)", bar);
    }

    hal_pressure_calibration_set(10.0f, 1.0f, 0);
    READ(2500.0f);
    TCHECK(near(bar, 5.0f, 0.01f), "range 10 bar: 2.5 V -> 5 bar (%.3f)", bar);
    hal_pressure_calibration_set(10.0f, 1.1f, -100);
    READ(2500.0f);
    TCHECK(near(bar, 5.4f, 0.01f), "scale 1.1, offset -100 mbar: 5.4 bar (%.3f)", bar);
    READ(300.0f);
    TCHECK(near(bar, -0.1f, 1e-4f), "offset applies after the clamp: -0.1 bar at 0.3 V (%.3f)", bar);
    hal_pressure_calibration_set(0.0f, -2.0f, 250);
    READ(2500.0f);
    TCHECK(near(bar, 5.75f, 0.01f), "non-positive range/scale ignored, offset +250 mbar taken (%.3f)", bar);
    hal_pressure_calibration_set(flRange, 1.0f, 0);
#undef READ
}

static void test_relay(void)
{
    bool on = true;
    TCHECK(!hal_relay_get(NULL) && hal_relay_get(&on) && !on, "relay state readable, off");
    int c0 = sl.slRelayCalls, l0 = lg.slRelayLogs;
    TCHECK(hal_relay_set(true) && led.ulApplied == 1023 && hal_relay_get(&on) && on, "relay on: duty 1023 applied");
    TCHECK(sl.slRelayCalls == c0 + 1 && sl.bRelay, "status LED told about the relay");
    for (int i = 0; i < 5; i++) hal_relay_set(true);
    TCHECK(lg.slRelayLogs == l0 + 1, "repeated relay_set(1) logs the edge only once");

    led.eSetRet = ESP_FAIL; c0 = sl.slRelayCalls;
    TCHECK(!hal_relay_set(false) && hal_relay_get(&on) && on && led.ulApplied == 1023,
           "duty write fails: false, commanded state unchanged");
    TCHECK(sl.slRelayCalls == c0, "failed write does not touch the status LED");
    led.eSetRet = ESP_OK; led.eUpdRet = ESP_FAIL;
    TCHECK(!hal_relay_set(false) && hal_relay_get(&on) && on, "duty update fails: false, state unchanged");
    led.eUpdRet = ESP_OK;
    TCHECK(hal_relay_set(false) && led.ulApplied == 0 && hal_relay_get(&on) && !on && !sl.bRelay, "relay off: duty 0");
}

static void test_chip_temp(bool bInstalled)
{
    float c = -1.0f;
    TCHECK(!hal_internal_temp_read(NULL), "chip temperature: NULL refused");
    if (!bInstalled) {
        TCHECK(!hal_internal_temp_read(&c) && c == 0.0f, "sensor not installed: false, 0.0");
        return;
    }
    ts.flC = 47.5f;
    TCHECK(hal_internal_temp_read(&c) && c == 47.5f, "chip temperature read");
    ts.eReadRet = ESP_FAIL; c = -1.0f;
    TCHECK(!hal_internal_temp_read(&c) && c == -1.0f, "read error: false, output untouched");
    ts.eReadRet = ESP_OK;
}

/* ---- devkit (HW1) -------------------------------------------------------------- */
static int run_hw1(void)
{
    strcpy(s_stFc.hw_rev, "HW1.0");
    const hal_pins_t *p = hal_pins();
    TCHECK(p->eSsr == GPIO_NUM_5 && p->eI2cSda == GPIO_NUM_8 && p->eI2cScl == GPIO_NUM_7,
           "HW1 pin map (SSR 5, I2C 8/7)");
    TCHECK(p->eLedRed == GPIO_NUM_NC && p->eCanTx == GPIO_NUM_NC && p->flSensorVdiv == 1.0f && !hal_can_available(),
           "HW1: no LEDs, no CAN, no divider");
    strcpy(s_stFc.hw_rev, "");
    TCHECK(hal_pins() == p, "empty hw_rev resolves to HW1");
    strcpy(s_stFc.hw_rev, "HW2.1");
    TCHECK(hal_pins() != p && hal_pins()->eSsr == GPIO_NUM_7, "before hal_setup the map follows the hw_rev");
    strcpy(s_stFc.hw_rev, "HW1.0");

    /* before hal_setup: relay write goes to the driver, chip sensor absent */
    test_chip_temp(false);

    /* fatal: I2C bus */
    adc.eBusRet = ESP_FAIL;
    TCHECK(!hal_setup(), "I2C bus error is fatal");
    adc.eBusRet = ESP_OK; adc.eAddRet = ESP_FAIL;
    TCHECK(!hal_setup(), "ADS1115 device error is fatal");
    adc.eAddRet = ESP_OK; led.eTimerRet = ESP_FAIL;
    TCHECK(!hal_setup(), "LEDC timer error is fatal");
    led.eTimerRet = ESP_OK; led.eChanRet = ESP_FAIL;
    TCHECK(!hal_setup(), "LEDC channel error is fatal");
    led.eChanRet = ESP_OK;

    /* regular bring-up, chip sensor failing (non-fatal) */
    memset(&rgb, 0, sizeof rgb); memset(s_aslResets, 0, sizeof s_aslResets);
    adc.slProbes = 0; adc.usProbeHit = 0x48; sl.slInit = 0;
    ts.eInstRet = ESP_FAIL;
    TCHECK(hal_setup(), "bring-up succeeds without the chip temperature sensor");
    test_chip_temp(false);
    ts.eInstRet = ESP_OK;
    TCHECK(hal_setup(), "bring-up succeeds");
    TCHECK(adc.stBusCfg.sda_io_num == GPIO_NUM_8 && adc.stBusCfg.scl_io_num == GPIO_NUM_7 &&
           adc.stDevCfg.device_address == 0x48, "I2C on 8/7, ADS1115 at 0x48");
    TCHECK(led.stCh.gpio_num == GPIO_NUM_5 && led.stCh.duty == 0 && led.ulApplied == 0 && led.stTm.freq_hz == 1000,
           "SSR on IO5, starts with duty 0 (pump off)");
    TCHECK(sl.slInit == 2, "status LEDs initialised");
    /* WS2812 blanking: 3 pins x 3 frames x 96 zero bits, inside a critical section */
    TCHECK(rgb.slSet == 2 * 3 * 3 * 96 && rgb.slClr == rgb.slSet && rgb.slMaxCrit == 1 && g_mock_crit_depth == 0,
           "RGB LED blanked on 48/38/21 (%d bit writes per setup), critical section balanced", rgb.slSet / 2);
    TCHECK(rgb.slSetBank1 == 2 * 2 * 3 * 96 && rgb.ulLastMask == (1u << 21), "GPIO 48/38 use the upper bank, 21 the lower");
    TCHECK(rgb.slLockAcq == rgb.slLockRel && rgb.slLockDel == rgb.slLockAcq && rgb.slLockAcq == 6, "frequency lock balanced");
    TCHECK(s_aslLevel[48] == 0 && s_aslLevel[38] == 0 && s_aslLevel[21] == 0, "RGB data pins left LOW");
    TCHECK(s_abOut[1] && s_aslLevel[1] == 1 && s_abOut[47] && s_aslLevel[47] == 1 && s_abOut[18] && s_aslLevel[18] == 1,
           "unused pins parked HIGH");
    TCHECK(s_abOut[4] && s_aslLevel[4] == 1, "IO4 has no function on the devkit: parked HIGH");
    TCHECK(s_aslResets[5] == 0 && s_aslResets[7] == 0 && s_aslResets[8] == 0 &&
           s_aslResets[19] == 0 && s_aslResets[20] == 0 && s_aslResets[0] == 0 && s_aslResets[3] == 0,
           "functional pins (SSR, I2C, USB, strapping) are not touched");

    /* pinned: a later change of the hw_rev string no longer changes the map */
    strcpy(s_stFc.hw_rev, "HW2.1");
    TCHECK(hal_pins() == p && !hal_can_available(), "pin map pinned by hal_setup");
    hal_can_standby_set(true);
    TCHECK(s_aslResets[21] == 2 /* the two blanking passes only */, "no CAN standby pin on HW1: no-op");

    test_adc_burst(1.0f);
    test_pressure_curve(1.0f);
    test_error_log_rate();
    test_relay();
    test_chip_temp(true);
    return tcheck_summary("hal (HW1)");
}

/* ---- 24-V board (HW2) ------------------------------------------------------------ */
static int run_hw2(void)
{
    strcpy(s_stFc.hw_rev, "HW2.1");
    const hal_pins_t *p = hal_pins();
    TCHECK(p->eSsr == GPIO_NUM_7 && p->eI2cSda == GPIO_NUM_17 && p->eI2cScl == GPIO_NUM_18,
           "HW2 pin map (SSR 7, I2C 17/18)");
    TCHECK(p->eLedRed == GPIO_NUM_15 && p->eLedGreen == GPIO_NUM_16 && p->eCanTx == GPIO_NUM_5 &&
           p->eCanRx == GPIO_NUM_4 && p->eCanStby == GPIO_NUM_21 && hal_can_available(), "HW2: LEDs 15/16, CAN 5/4, standby 21");
    TCHECK(near(p->flSensorVdiv, 0.6f, 1e-6f), "HW2: input divider 0.6");

    memset(&rgb, 0, sizeof rgb); memset(s_aslResets, 0, sizeof s_aslResets);
    s_aslLevel[21] = 0;
    TCHECK(hal_setup(), "bring-up succeeds");
    TCHECK(rgb.slSet == 0, "no RGB blanking on HW2");
    TCHECK(s_abOut[21] && s_aslLevel[21] == 1, "CAN transceiver parked in standby (IO21 HIGH)");
    TCHECK(adc.stBusCfg.sda_io_num == GPIO_NUM_17 && adc.stBusCfg.scl_io_num == GPIO_NUM_18 && led.stCh.gpio_num == GPIO_NUM_7,
           "I2C on 17/18, SSR on IO7");
    TCHECK(s_abOut[8] && s_aslLevel[8] == 1 && s_abOut[48] && s_aslLevel[48] == 1 && s_abOut[6] && s_aslLevel[6] == 1,
           "HW2 unused pins parked HIGH (incl. the unrouted IO6)");
    TCHECK(s_aslResets[4] == 0 && s_aslResets[5] == 0 && s_aslResets[15] == 0 && s_aslResets[16] == 0 &&
           s_aslResets[17] == 0 && s_aslResets[18] == 0 && s_aslResets[7] == 0,
           "CAN, LED, I2C and SSR pins are not parked");
    hal_can_standby_set(false);
    TCHECK(s_abOut[21] && s_aslLevel[21] == 0, "standby released: IO21 LOW");
    hal_can_standby_set(true);
    TCHECK(s_aslLevel[21] == 1, "standby again: IO21 HIGH");
    strcpy(s_stFc.hw_rev, "HW1.0");
    TCHECK(hal_pins() == p, "pin map pinned by hal_setup");

    test_adc_burst(0.6f);
    test_pressure_curve(0.6f);
    test_relay();
    test_chip_temp(true);
    return tcheck_summary("hal (HW2)");
}

int main(int argc, char **argv)
{
    return (argc > 1 && !strcmp(argv[1], "hw2")) ? run_hw2() : run_hw1();
}
