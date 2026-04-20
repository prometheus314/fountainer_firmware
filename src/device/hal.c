// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "hal.h"
#include "esp_timer.h"
#include "debug.h"
#include "status_led.h"
#include "factory_config.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/temperature_sensor.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_pm.h"
#include "esp_rom_sys.h"
#include "soc/gpio_reg.h"

#define TAG "hal"

/* =============================================================
 * hal.c — board I/O: ADS1115 pressure ADC (I2C), SSR via LEDC PWM,
 * chip temperature sensor, GPIO housekeeping (unused pins, WS2812
 * blanking, CAN standby) and the runtime pin map (HW1 devkit vs.
 * HW2 24-V PCB, selected by the factory hw_rev).
 *
 * Contexts: hal_setup() runs once in main_init; hal_pressure_* and
 * hal_relay_set run in the 200-ms pump task (no locking — single
 * caller by design); hal_relay_set is additionally called from
 * main (pre-reboot / init failure) and hal_relay_get from the
 * command path. hal_internal_temp_read runs in task_measure.
 * Downstream: status_led (relay blink), factory_config (pin map).
 * Upstream: pump_task, task_measure, canopen_task, main, command.
 * ============================================================= */

/* --- I2C bus / ADS1115 (12/16-bit ADC for the 0-5V pressure sensor) ---------- */
#define HAL_I2C_PORT       I2C_NUM_0
#define ADS1115_ADDR       0x48      /* ADDR -> GND                              */
#define ADS1115_REG_CONV   0x00
#define ADS1115_REG_CFG    0x01
/* Single-Shot, AIN0-GND, PGA = +-4,096 V, 250 SPS, comparator disabled.
 * Rate choice from the noise measurement series (plan 5.2): 860 SPS
 * (1.2-ms integration) raised the per-sample noise enough to eat most of
 * the trimming gain (burst spread up to 5 mV); 250 SPS (DR=101, ~4-ms
 * integration) keeps the ADC's intrinsic filtering AND allows a 4-sample
 * burst in ~18 ms per 200-ms control cycle. */
#define ADS1115_CFG_HI     0xC3
#define ADS1115_CFG_LO     0xA3
/* Burst parameters (consolidation plan 5.2): 4 conversions, drop min+max,
 * average the middle two — suppresses single spikes BEFORE the EMA. */
#define ADS1115_BURST_N    4
#define ADS1115_POLL_US    500       /* conversion-ready poll step           */
#define ADS1115_POLL_MAX   14        /* ~7 ms upper bound per conversion     */
#define ADS1115_FSR_V      4.096f    /* Full-scale range at PGA +-4,096 V        */
#define ADS1115_RES        32768.0f  /* 2^15 (signed)                            */
/* Spannungsteiler-Verhaeltnis V_adc/V_sensor: boardabhaengig (hal_pins).
 * Devkit: kein Teiler (ADS1115 an 5 V, Sensor max 4,5 V direkt).
 * 24V-PCB: 10k/15k vor dem ADS1115 (der dort an 3V3 laeuft) -> 0,6. */
#define HAL_VDIV_RATIO     (hal_pins()->flSensorVdiv)

/* Pressure sensor curve: 0,5 V -> 0 PSI, 4,5 V -> 500 PSI. The skeleton
 * pipeline (data_store, fountain_controlling) calculates in bar -> conversion. */
#define PRESSURE_V_MIN     0.5f
#define PRESSURE_V_MAX     4.5f
#define PRESSURE_MAX_PSI   500.0f
#define PSI_TO_BAR         0.0689476f

/* --- LEDC / SSR (pump) ------------------------------------------------------- */
#define HAL_LEDC_TIMER     LEDC_TIMER_0
#define HAL_LEDC_MODE      LEDC_LOW_SPEED_MODE
#define HAL_LEDC_CHANNEL   LEDC_CHANNEL_0
#define HAL_LEDC_DUTY_BITS LEDC_TIMER_10_BIT       /* 0..1023                     */
#define HAL_LEDC_DUTY_MAX  ((1u << HAL_LEDC_DUTY_BITS) - 1u)
#define HAL_LEDC_FREQ_HZ   1000

/* --- Internal handles ------------------------------------------------------- */
/* s_i2c_bus/s_ads1115: IDF new-I2C-master handles (NULL until hal_setup);
 * s_tsens: NULL when the chip sensor failed to install (reads return false);
 * s_relay_on: last duty written by hal_relay_set — the "commanded" state,
 * not a readback of the GPIO. */
static i2c_master_bus_handle_t     s_i2c_bus  = NULL;
static i2c_master_dev_handle_t     s_ads1115  = NULL;
static temperature_sensor_handle_t s_tsens    = NULL;
static bool                        s_relay_on  = false;

/* ============================================================================
 * ADS1115
 * ========================================================================== */
/* ads1115_convert_once — one single-shot conversion, result as signed 16-bit raw.
 *
 * One single-shot conversion @860 SPS: start, poll the OS (conversion
 * ready) bit instead of a fixed delay (the 100-Hz FreeRTOS tick is far too
 * coarse for 1.2-ms conversions -> short us-polling), read the result.
 * (The config bytes actually select 250 SPS, see ADS1115_CFG_*; the poll
 * loop bounds the wait at ADS1115_POLL_MAX * ADS1115_POLL_US ~ 7 ms.)
 * Each I2C transaction has a 100-ms timeout; without a device on the bus every
 * call fails fast with the IDF error (devkit without ADS1115: ESP_ERR_NOT_FOUND
 * / NACK). Returns the esp_err_t of the failing step or ESP_ERR_TIMEOUT.
 * Called by: ads1115_read_raw (pump task context)
 * Calls: i2c_master_transmit, i2c_master_transmit_receive, esp_rom_delay_us
 */
static esp_err_t ads1115_convert_once(int16_t *pslRaw)
{
    uint8_t cfg[3] = { ADS1115_REG_CFG, ADS1115_CFG_HI, ADS1115_CFG_LO };
    esp_err_t e = i2c_master_transmit(s_ads1115, cfg, sizeof(cfg), 100);
    if (e != ESP_OK) return e;

    uint8_t reg = ADS1115_REG_CFG;
    uint8_t buf[2] = { 0 };
    bool bReady = false;
    for (int i = 0; i < ADS1115_POLL_MAX; i++) {
        esp_rom_delay_us(ADS1115_POLL_US);
        e = i2c_master_transmit_receive(s_ads1115, &reg, 1, buf, 2, 100);
        if (e != ESP_OK) return e;
        if (buf[0] & 0x80) { bReady = true; break; }   /* OS=1: idle */
    }
    if (!bReady) return ESP_ERR_TIMEOUT;

    reg = ADS1115_REG_CONV;
    e = i2c_master_transmit_receive(s_ads1115, &reg, 1, buf, 2, 100);
    if (e != ESP_OK) return e;

    *pslRaw = (int16_t)((buf[0] << 8) | buf[1]);
    return ESP_OK;
}

/* Burst noise figure of the last successful burst (max-min, in mV at the
 * sensor) — read by the pump task only (same context as the read itself). */
static uint32_t s_ulBurstNoiseMv;

/* hal_pressure_noise_mv_get — spread (max-min, sensor mV) of the last good burst.
 *
 * Diagnostic for wiring/grounding problems. Not updated on failed bursts.
 * Called by: mirror_dps (src/device/pump_task.c) -> DP_REF(Fon_Sensor_Noise_mV)
 * Related: ads1115_read_raw
 */
uint32_t hal_pressure_noise_mv_get(void) { return s_ulBurstNoiseMv; }

/* ads1115_read_raw — burst of ADS1115_BURST_N conversions, trimmed mean.
 *
 * Burst read with outlier trimming: ADS1115_BURST_N conversions; with all
 * four good, min+max are dropped and the middle two averaged. Degrades
 * gracefully: >=2 good samples -> plain average; fewer -> error (ESP_FAIL).
 * Also refreshes s_ulBurstNoiseMv. ~18 ms per burst with a present ADC; up
 * to 4 x 100 ms I2C timeouts worst case without one.
 * Called by: hal_pressure_mv_read
 * Calls: ads1115_convert_once
 */
static esp_err_t ads1115_read_raw(int16_t *pslRaw)
{
    int32_t aslS[ADS1115_BURST_N];
    int slN = 0;
    for (int i = 0; i < ADS1115_BURST_N; i++) {
        int16_t slV = 0;
        if (ads1115_convert_once(&slV) == ESP_OK)
            aslS[slN++] = slV;
    }
    if (slN < 2) return ESP_FAIL;

    int32_t slMin = aslS[0], slMax = aslS[0], slSum = 0;
    for (int i = 0; i < slN; i++) {
        if (aslS[i] < slMin) slMin = aslS[i];
        if (aslS[i] > slMax) slMax = aslS[i];
        slSum += aslS[i];
    }
    if (slN == ADS1115_BURST_N)
        *pslRaw = (int16_t)((slSum - slMin - slMax) / (slN - 2));
    else
        *pslRaw = (int16_t)(slSum / slN);

    /* Spread in sensor-mV (LSB = FSR/2^15 / divider). */
    s_ulBurstNoiseMv = (uint32_t)((float)(slMax - slMin) *
                                  (ADS1115_FSR_V / ADS1115_RES) /
                                  HAL_VDIV_RATIO * 1000.0f + 0.5f);
    return ESP_OK;
}

/* hal_i2c_scan — boot-time bus scan 0x08..0x77, logs every responding address.
 *
 * Diagnostic only (wiring/pull-up check); result does not influence the init.
 * Takes up to ~112 x 50 ms on an empty bus.
 * Called by: i2c_init
 * Calls: i2c_master_probe
 */
static void hal_i2c_scan(void)
{
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "I2C-Scan (SDA=%d SCL=%d):",
            (int)HAL_I2C_SDA_GPIO, (int)HAL_I2C_SCL_GPIO);
    bool bFound = false;
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        if (i2c_master_probe(s_i2c_bus, addr, 50) == ESP_OK) {
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "  device 0x%02X", addr);
            bFound = true;
        }
    }
    if (!bFound)
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "  no I2C device found — check wiring/pull-ups");
}

/* ============================================================================
 * Initialization
 * ========================================================================== */
/* i2c_init — create the I2C master bus (internal pull-ups) and add the ADS1115.
 *
 * Pins from hal_pins(). Adding the device succeeds even if no ADS1115 is
 * present (the new driver does not probe) — the absence only shows up as
 * read errors later (devkit: "ADS1115 read error" every cycle).
 * Called by: hal_setup
 * Calls: i2c_new_master_bus, hal_i2c_scan, i2c_master_bus_add_device
 */
static esp_err_t i2c_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port                     = HAL_I2C_PORT,
        .sda_io_num                   = HAL_I2C_SDA_GPIO,
        .scl_io_num                   = HAL_I2C_SCL_GPIO,
        .clk_source                   = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt            = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t e = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (e != ESP_OK) return e;

    hal_i2c_scan();

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = ADS1115_ADDR,
        .scl_speed_hz    = 100000,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_ads1115);
}

/* ssr_init — configure LEDC timer 0 / channel 0 (1 kHz, 10 bit) on the SSR pin.
 *
 * Duty starts at 0 = pump OFF (safe default). The relay is driven as a
 * 0 % / 100 % duty "PWM", so the pin is a steady level in both states.
 * Called by: hal_setup
 * Related: hal_relay_set
 */
static esp_err_t ssr_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = HAL_LEDC_MODE,
        .duty_resolution = HAL_LEDC_DUTY_BITS,
        .timer_num       = HAL_LEDC_TIMER,
        .freq_hz         = HAL_LEDC_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t e = ledc_timer_config(&timer_cfg);
    if (e != ESP_OK) return e;

    ledc_channel_config_t ch_cfg = {
        .speed_mode = HAL_LEDC_MODE,
        .channel    = HAL_LEDC_CHANNEL,
        .timer_sel  = HAL_LEDC_TIMER,
        .intr_type  = LEDC_INTR_DISABLE,
        .gpio_num   = HAL_SSR_GPIO,
        .duty       = 0,            /* pump off (safe default) */
        .hpoint     = 0,
    };
    return ledc_channel_config(&ch_cfg);
}

/* tsens_init — install + enable the ESP32-S3 on-chip temperature sensor (-10..80).
 *
 * Non-critical: hal_setup only logs a failure; s_tsens stays NULL and
 * hal_internal_temp_read returns false.
 * Called by: hal_setup
 */
static esp_err_t tsens_init(void)
{
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    esp_err_t e = temperature_sensor_install(&cfg, &s_tsens);
    if (e != ESP_OK) return e;
    return temperature_sensor_enable(s_tsens);
}

/* --- On-board WS2812 RGB LED: force OFF at boot ------------------------------
 * The DevKitC-1 carries an addressable RGB LED (GPIO48 on v1.0 boards, GPIO38
 * on v1.1). A one-time DHT wiring scan (v4.27.3-.5) latched garbage into it
 * (solid white) and a WS2812 HOLDS its last frame as long as it is powered —
 * chip resets do not clear it. We do not use the LED, so blank both candidate
 * pins with an explicit all-zero frame at every boot. */
static portMUX_TYPE s_rgb_mux = portMUX_INITIALIZER_UNLOCKED;

/* IRAM: the WS2812 bit timing is sub-microsecond. Running from flash, a
 * cache stall between the level writes stretches T0H past the 0/1 threshold
 * and the "black" frame turns into garbage (that is exactly a lit-white
 * failure mode). IRAM + disabled interrupts makes the loop deterministic.
 * CAUTION cycle budget: this project runs at 160 MHz with DFS (80..160) —
 * timing MUST use the MEASURED ticks/us, never a hardcoded clock. A frame
 * timed for 240 MHz stretches every 0-bit past the threshold and paints the
 * LED solid WHITE (exactly the bug this replaces). */
/* rgb_frame_send_zeros — bit-bang iBits WS2812 "0" bits on one GPIO (IRAM).
 *
 * Uses direct W1TS/W1TC register writes and the CPU cycle counter; runs inside
 * portENTER_CRITICAL(s_rgb_mux) for the whole frame (~1.25 us x iBits, i.e.
 * ~120 us for 96 bits — interrupts are off for that long).
 * Called by: rgb_led_blank (boot only, devkit only)
 */
static void IRAM_ATTR rgb_frame_send_zeros(uint32_t ulRegSet, uint32_t ulRegClr,
                                           uint32_t ulMask, int iBits,
                                           uint32_t ulTicksPerUs)
{
    const uint32_t ulHighCyc = (ulTicksPerUs * 35) / 100;   /* T0H ~0.35 us  */
    const uint32_t ulLowCyc  = (ulTicksPerUs * 90) / 100;   /* T0L ~0.90 us  */
    portENTER_CRITICAL(&s_rgb_mux);
    for (int i = 0; i < iBits; i++) {
        uint32_t ulStart = esp_cpu_get_cycle_count();
        REG_WRITE(ulRegSet, ulMask);
        while (esp_cpu_get_cycle_count() - ulStart < ulHighCyc) { }
        REG_WRITE(ulRegClr, ulMask);
        while (esp_cpu_get_cycle_count() - ulStart < ulHighCyc + ulLowCyc) { }
    }
    portEXIT_CRITICAL(&s_rgb_mux);
}

/* rgb_led_blank — drive an all-zero frame to a (possible) WS2812 on ePin.
 *
 * Configures the pin as output LOW, pins the CPU clock with a temporary
 * ESP_PM_CPU_FREQ_MAX lock (DFS would rescale the cycle counter mid-frame),
 * sends 3 x 4 LEDs x 24 zero bits with >280 us latch gaps, then leaves the
 * pin LOW. Lock is released and deleted again. Boot-time only.
 * Called by: hal_setup (devkit/HW1 only: GPIO 48, 38, 21)
 * Calls: rgb_frame_send_zeros, esp_pm_lock_create/acquire/release/delete
 */
static void rgb_led_blank(gpio_num_t ePin)
{
    /* Direct W1TS/W1TC register writes, bank-aware (GPIO 0..31 vs 32..48). */
    const bool     bBank1   = (ePin >= 32);
    const uint32_t ulMask   = 1UL << (bBank1 ? (ePin - 32) : ePin);
    const uint32_t ulRegSet = bBank1 ? GPIO_OUT1_W1TS_REG : GPIO_OUT_W1TS_REG;
    const uint32_t ulRegClr = bBank1 ? GPIO_OUT1_W1TC_REG : GPIO_OUT_W1TC_REG;

    gpio_reset_pin(ePin);
    gpio_set_direction(ePin, GPIO_MODE_OUTPUT);
    gpio_set_level(ePin, 0);

    /* Pin the CPU frequency while bit-banging: DFS switching mid-frame
     * would silently rescale the cycle counter. */
    esp_pm_lock_handle_t hLock = NULL;
    bool bLocked =
        esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "ws2812", &hLock) == ESP_OK
        && esp_pm_lock_acquire(hLock) == ESP_OK;

    /* 3 attempts x 4 chained LEDs worth of zero bits, each followed by a
     * >280 us LOW latch gap — belt and braces against a single bad frame. */
    for (int iTry = 0; iTry < 3; iTry++) {
        esp_rom_delay_us(300);
        rgb_frame_send_zeros(ulRegSet, ulRegClr, ulMask, 4 * 24,
                             esp_rom_get_cpu_ticks_per_us());
    }
    esp_rom_delay_us(300);

    if (bLocked) esp_pm_lock_release(hLock);
    if (hLock)   esp_pm_lock_delete(hLock);
    /* Leave the pin driven LOW so the LED input cannot pick up noise. */
}

/* --- Runtime pin map (see hal.h) ---------------------------------------------
 * Keyed off the factory hw_revision. "HW2" prefix selects the
 * fountainer_hw_24v PCB; everything else (incl. missing factory partition)
 * keeps the DevKitC testbed wiring — bit-identical legacy behaviour. */
static const hal_pins_t s_stPinsHw1 = {
    .eDht = GPIO_NUM_4,  .eI2cSda = GPIO_NUM_8,  .eI2cScl = GPIO_NUM_7,
    .eSsr = GPIO_NUM_5,  .eLedRed = GPIO_NUM_NC, .eLedGreen = GPIO_NUM_NC,
    .flSensorVdiv = 1.0f,
    .eCanTx = GPIO_NUM_NC, .eCanRx = GPIO_NUM_NC, .eCanStby = GPIO_NUM_NC,
};
static const hal_pins_t s_stPinsHw2 = {
    /* IO6 is not routed on the 24V PCB — safe dummy for the (absent) DHT:
     * the driver toggles a dead pin, reads time out, task_measure treats it
     * as "sensor missing" exactly like an unplugged sensor on the devkit. */
    .eDht = GPIO_NUM_6,  .eI2cSda = GPIO_NUM_17, .eI2cScl = GPIO_NUM_18,
    .eSsr = GPIO_NUM_7,  .eLedRed = GPIO_NUM_15, .eLedGreen = GPIO_NUM_16,
    /* Eingangsteiler R17/R20 = 10k/15k -> 15/(10+15) (Bring-up 2026-09-20,
     * FERTIGUNG_README Nachtrag): ohne Korrektur ~40 % zu wenig Druck. */
    .flSensorVdiv = 15.0f / 25.0f,
    /* CAN (KiCad esp32.kicad_sch): CAN_TX = IO5, CAN_RX = IO4, CAN_PWDN =
     * IO21 -> TJA1051T/3 S pin (internal pull-up = standby when floating). */
    .eCanTx = GPIO_NUM_5, .eCanRx = GPIO_NUM_4, .eCanStby = GPIO_NUM_21,
};

/* hal_pins — the pin map for this board from the factory hw_rev.
 *
 * "HW2..." -> s_stPinsHw2 (24-V PCB), anything else (incl. no factory
 * partition) -> s_stPinsHw1 (devkit). Resolved on every call until hal_setup
 * (which runs after factory_config_init) pins the result in s_pstPins; the
 * macros HAL_*_GPIO / HAL_VDIV_RATIO use it in the pump cycle and in timer
 * callbacks. Safe before factory_config_init (resolves to HW1 then).
 * Called by: HAL_*_GPIO macros, hal_board_is_hw2, canopen_task.c (driver_start,
 *            canopen_init log), status_led.c, onewire via HAL_DHT_GPIO
 * Calls: factory_config_get
 */
static const hal_pins_t *s_pstPins;    /* pinned by hal_setup */

const hal_pins_t *hal_pins(void)
{
    if (s_pstPins) return s_pstPins;
    const char *pstrRev = factory_config_get()->hw_rev;
    return (strncmp(pstrRev, "HW2", 3) == 0) ? &s_stPinsHw2 : &s_stPinsHw1;
}

/* hal_board_is_hw2 — true on the fountainer_hw_24v PCB (pin map == HW2 table).
 *
 * Called by: unused_pins_park_high, hal_setup
 */
static bool hal_board_is_hw2(void)
{
    return hal_pins() == &s_stPinsHw2;
}

/* All GPIOs that carry no function on the board at hand, driven HIGH as
 * outputs. Defined levels (no floating inputs), and HIGH — not LOW — on
 * purpose: the devkit's status LEDs (TX/RX of the CH343 USB-serial bridge
 * on 43/44, and others) sit between 3V3 and the signal, i.e. ACTIVE-LOW.
 * Grounding the pins lit them all up (observed on this bench); HIGH keeps
 * them dark. 43/44 are UART0 and since the console moved there (CP2102N on
 * the 24V PCB has no other channel) they are NEVER parked any more — on the
 * devkit that merely lights the CH343 activity LEDs with console traffic.
 * NOT in the devkit list: 4 DHT, 5 SSR, 7/8 I2C, 19/20 USB-JTAG, 26..37
 * flash/PSRAM, 0/3/45/46 strapping (left at reset defaults — the boot ROM
 * must be free to sample them), 21/38/48 WS2812 RGB candidates depending on
 * board revision (blanked + idle LOW, see rgb_led_blank).
 * NOT in the HW2 list: 4/5 CAN RX/TX (transceiver push-pull drives RX —
 * never drive against it), 6 DHT dummy, 7 SSR, 15/16 LEDs, 17/18 I2C,
 * 21 CAN standby (driven high separately), 35..37 octal-PSRAM (N16R8!),
 * 39..42 JTAG header J4, 43/44 UART0 console via CP2102N. */
/* unused_pins_park_high — drive every functionless GPIO of this board HIGH.
 *
 * Picks the HW1 or HW2 list (see the rationale above), resets each pin and
 * sets it as output level 1. Boot-time only.
 * Called by: hal_setup
 * Calls: hal_board_is_hw2, gpio_reset_pin/set_direction/set_level
 */
static void unused_pins_park_high(void)
{
    static const gpio_num_t aeUnusedHw1[] = {
        GPIO_NUM_1,  GPIO_NUM_2,  GPIO_NUM_6,  GPIO_NUM_9,  GPIO_NUM_10,
        GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13, GPIO_NUM_14, GPIO_NUM_15,
        GPIO_NUM_16, GPIO_NUM_17, GPIO_NUM_18, GPIO_NUM_39, GPIO_NUM_40,
        GPIO_NUM_41, GPIO_NUM_42, GPIO_NUM_47,
    };
    static const gpio_num_t aeUnusedHw2[] = {
        GPIO_NUM_1,  GPIO_NUM_2,  GPIO_NUM_8,  GPIO_NUM_9,  GPIO_NUM_10,
        GPIO_NUM_11, GPIO_NUM_12, GPIO_NUM_13, GPIO_NUM_14, GPIO_NUM_19,
        GPIO_NUM_20, GPIO_NUM_38, GPIO_NUM_47, GPIO_NUM_48,
    };
    const gpio_num_t *aeUnused = hal_board_is_hw2() ? aeUnusedHw2 : aeUnusedHw1;
    size_t szCount = hal_board_is_hw2()
                         ? sizeof(aeUnusedHw2) / sizeof(aeUnusedHw2[0])
                         : sizeof(aeUnusedHw1) / sizeof(aeUnusedHw1[0]);
    for (size_t i = 0; i < szCount; i++) {
        gpio_reset_pin(aeUnused[i]);
        gpio_set_direction(aeUnused[i], GPIO_MODE_OUTPUT);
        gpio_set_level(aeUnused[i], 1);
    }
}

/* hal_can_standby_set — drive the TJA1051T/3 S pin (HIGH = silent/standby).
 *
 * Re-initialises the pin as output on every call (idempotent). No-op on
 * boards without a CAN standby pin (devkit).
 * Called by: hal_setup (standby at boot, HW2), driver_start/driver_stop
 *            (src/device/canopen_task.c)
 * Related: hal_can_available
 */
void hal_can_standby_set(bool bStandby)
{
    gpio_num_t ePin = hal_pins()->eCanStby;
    if (ePin == GPIO_NUM_NC) return;
    gpio_reset_pin(ePin);
    gpio_set_direction(ePin, GPIO_MODE_OUTPUT);
    gpio_set_level(ePin, bStandby ? 1 : 0);
}

/* hal_can_available — true if the pin map has CAN TX and RX (transceiver fitted).
 *
 * Called by: canopen_init (decides between a real driver and the idle no-op)
 */
bool hal_can_available(void)
{
    return hal_pins()->eCanTx != GPIO_NUM_NC && hal_pins()->eCanRx != GPIO_NUM_NC;
}

/* hal_setup — one-time board bring-up (named hal_setup, see hal.h for why).
 *
 * Order: WS2812 blanking (devkit) or CAN standby (HW2); park unused pins HIGH;
 * status LEDs; I2C bus + ADS1115 (FATAL on error -> main_init aborts);
 * SSR/LEDC (FATAL); chip temperature sensor (non-fatal, logged). The relay
 * starts OFF (duty 0). Runs in the main task before any worker task exists.
 * Called by: main_init (INIT_STEP, src/main/main.c), after factory_config_init
 * Calls: rgb_led_blank, hal_can_standby_set, unused_pins_park_high,
 *        status_led_init, i2c_init, ssr_init, tsens_init
 */
bool hal_setup(void)
{
    /* Pin the pin map (factory_config is initialised by now): hal_pins() is
     * called from the pump cycle, timer callbacks and critical sections and
     * must not re-derive the board from the hw_rev string every time. */
    s_pstPins = hal_pins();

    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "init (board=%s)",
            hal_board_is_hw2() ? "HW2/fountainer_hw_24v" : "HW1/devkit");

    if (!hal_board_is_hw2()) {
        /* Devkit: WS2812 sits on 48, 38 or 21 depending on board revision —
         * blank all three (0,0,0 = off), they stay driven LOW (data idle). */
        rgb_led_blank(GPIO_NUM_48);
        rgb_led_blank(GPIO_NUM_38);
        rgb_led_blank(GPIO_NUM_21);
    } else {
        /* 24V PCB: IO21 is the TJA1051T/3 S pin (net CAN_PWDN). Hold the
         * transceiver in silent mode until the CANopen task has the TWAI
         * driver running (canopen_task.c -> hal_can_standby_set(false)). */
        hal_can_standby_set(true);
    }
    unused_pins_park_high();

    /* Status LEDs (HW2.x only; no-op without LED pins): both on for 5 s at
     * power-up, then the green one signals server communication (1 Hz). */
    status_led_init();

    esp_err_t e = i2c_init();
    if (e != ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "I2C/ADS1115 init error=%d", (int)e);
        return false;
    }
    e = ssr_init();
    if (e != ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "SSR/LEDC init error=%d", (int)e);
        return false;
    }
    /* Internal temperature sensor is not critical -> only log the error. */
    e = tsens_init();
    if (e != ESP_OK)
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "internal temperature sensor unavailable (error=%d)", (int)e);

    return true;
}

/* ============================================================================
 * Public API
 * ========================================================================== */
/* hal_relay_set — switch the SSR (pump) on/off via LEDC duty 100 % / 0 %.
 *
 * Writes the duty and latches it; on an LEDC error returns false WITHOUT
 * updating s_relay_on (pump_task treats that as an actuator fault,
 * LOG_EVT_PM_RELAY_FAIL). Mirrors the state to the green status LED and logs
 * "relay_set(x)" at DBG_LVL_MEDIUM on state CHANGES only (the pump task calls
 * this every 200 ms).
 * Safety-relevant: also used to force the pump off before any reboot.
 * Called by: pump_task_cycle (every cycle), glue_pre_reboot + app_main
 *            failure path (src/main/main.c)
 * Calls: ledc_set_duty, ledc_update_duty, status_led_relay_active
 * Related: hal_relay_get, s_relay_on, DP_REF(Fon_Relay_Output) (pump_task)
 */
bool hal_relay_set(bool bOn)
{
    uint32_t ulDuty = bOn ? HAL_LEDC_DUTY_MAX : 0;     /* on/off via duty 100%/0% */
    if (ledc_set_duty(HAL_LEDC_MODE, HAL_LEDC_CHANNEL, ulDuty) != ESP_OK) return false;
    if (ledc_update_duty(HAL_LEDC_MODE, HAL_LEDC_CHANNEL) != ESP_OK)      return false;
    s_relay_on = bOn;
    /* Status-LED: gruen blinkt, solange das SSR geschaltet ist (idempotent —
     * der Pump-Task ruft relay_set jeden Zyklus auf). */
    status_led_relay_active(bOn);
    /* Log edges only — the pump task calls this every 200 ms. */
    static int s_slLastLogged = -1;
    if ((int)bOn != s_slLastLogged) {
        s_slLastLogged = (int)bOn;
        logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "relay_set(%d)", (int)bOn);
    }
    return true;
}

/* hal_relay_get — last COMMANDED relay state (not a hardware readback).
 *
 * Called by: command_execute (fills command_result_t.bRelayOn)
 * Related: hal_relay_set
 */
bool hal_relay_get(bool *pbOutOn)
{
    if (!pbOutOn) return false;
    *pbOutOn = s_relay_on;
    return true;
}

/* hal_pressure_mv_read — one trimmed ADC burst, converted to sensor millivolts.
 *
 * V_sensor = raw * FSR/2^15 / divider-ratio (board-specific, hal_pins);
 * negative readings clamp to 0. On ADC failure logs "ADS1115 read error" at
 * DBG_LVL_LOW (first failure, then once per minute with the total) and returns
 * false. Pump task context only (no locking).
 * Called by: hal_pressure_read
 * Calls: ads1115_read_raw
 * Related: HAL_VDIV_RATIO, DP_REF(Fon_Sensor_Voltage_mV) (mirrored by pump_task)
 */
static bool hal_pressure_mv_read(uint32_t *pulOutMv)
{
    if (!pulOutMv) return false;
    int16_t slRaw = 0;
    if (ads1115_read_raw(&slRaw) != ESP_OK) {
        /* First failure at once, then one line per minute with the
         * count (a devkit without ADC fails 5x/s forever). */
        static uint32_t s_ulFails, s_ulLastLogMs;
        uint32_t ulNow = (uint32_t)(esp_timer_get_time() / 1000ULL);
        s_ulFails++;
        if (s_ulFails == 1 || ulNow - s_ulLastLogMs >= 60000u) {
            s_ulLastLogMs = ulNow;
            logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "ADS1115 read error (%lu total)",
                    (unsigned long)s_ulFails);
        }
        return false;
    }
    float flVAds    = (float)slRaw * (ADS1115_FSR_V / ADS1115_RES);  /* V at ADS pin */
    float flVSensor = flVAds / HAL_VDIV_RATIO;                       /* V at sensor  */
    if (flVSensor < 0.0f) flVSensor = 0.0f;
    *pulOutMv = (uint32_t)(flVSensor * 1000.0f + 0.5f);
    /* No per-sample trace line: the result is visible as
     * DP_REF(Fon_Sensor_Voltage_mV) (mirrored by pump_task every cycle). */
    return true;
}

/* Runtime-changeable sensor curve (work package 5): full scale keeps the
 * original hardware value (500 PSI = 34.47 bar) as its default, but range/
 * scale/offset come from the Fon_Sensor_* datapoints via this setter. */
static float s_flPressRangeBar   = PRESSURE_MAX_PSI * PSI_TO_BAR;
static float s_flPressScale      = 1.0f;
static float s_flPressOffsetBar  = 0.0f;

/* hal_pressure_calibration_set — update the runtime sensor curve.
 *
 * Non-positive range/scale are ignored (keep the previous value); the offset
 * arrives in mbar and is stored in bar. Written once per second from the pump
 * task (config_from_dps) in the same context that reads it — no locking.
 * Called by: config_from_dps (src/device/pump_task.c) with Fon_Sensor_Range_Bar,
 *            Fon_Sensor_Scale, Fon_Sensor_Offset
 * Related: hal_pressure_read
 */
void hal_pressure_calibration_set(float flRangeBar, float flScale,
                                  int16_t sOffsetMbar)
{
    if (flRangeBar > 0.0f) s_flPressRangeBar = flRangeBar;
    if (flScale > 0.0f)    s_flPressScale = flScale;
    s_flPressOffsetBar = (float)sOffsetMbar / 1000.0f;
}

/* hal_pressure_read — mV and bar from ONE burst (either output may be NULL).
 *
 * bar = clamp((V - 0.5) / 4.0 * range, 0..range) * scale + offset. Note the
 * clamp happens BEFORE scale/offset, so the final value can exceed range or
 * drop below 0 when scale/offset are set. Returns false on ADC failure (then
 * neither output is written).
 * Called by: pump_task_cycle (5 Hz)
 * Calls: hal_pressure_mv_read
 * Related: hal_pressure_calibration_set, PRESSURE_V_MIN/MAX
 */
bool hal_pressure_read(uint32_t *pulOutMv, float *pflOutBar)
{
    uint32_t ulMv = 0;
    if (!hal_pressure_mv_read(&ulMv)) return false;
    if (pulOutMv) *pulOutMv = ulMv;

    if (pflOutBar) {
        float flV   = (float)ulMv / 1000.0f;
        float flBar = (flV - PRESSURE_V_MIN) / (PRESSURE_V_MAX - PRESSURE_V_MIN)
                      * s_flPressRangeBar;
        if (flBar < 0.0f)               flBar = 0.0f;
        if (flBar > s_flPressRangeBar)  flBar = s_flPressRangeBar;
        *pflOutBar = flBar * s_flPressScale + s_flPressOffsetBar;
    }
    return true;
}

/* hal_internal_temp_read — ESP32-S3 die temperature in °C.
 *
 * false (output 0.0) if the sensor was not installed or the read fails.
 * Called by: measure_task_cycle (src/device/task_measure.c, every 5 s)
 * Related: tsens_init, DP_REF(System_Temperature)
 */
bool hal_internal_temp_read(float *pflOutCelsius)
{
    if (!pflOutCelsius) return false;
    if (!s_tsens) { *pflOutCelsius = 0.0f; return false; }
    float flC = 0.0f;
    if (temperature_sensor_get_celsius(s_tsens, &flC) != ESP_OK) return false;
    *pflOutCelsius = flC;
    return true;
}

