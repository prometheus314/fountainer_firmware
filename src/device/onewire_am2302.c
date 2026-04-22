// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "onewire_am2302.h"
#include "hal.h"          /* HAL_DHT_GPIO */
#include "debug.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"

#define TAG "am2302"

/* =============================================================
 * onewire_am2302.c — bit-banged AM2302/DHT22 driver.
 *
 * One read = 2 ms start pulse, then the 40-bit frame sampled inside
 * a spinlock critical section (interrupts off on this core for up to
 * ~5 ms on a healthy sensor, bounded by the per-phase timeouts on a
 * dead one). The three s_ucLast.. and s_ulLast.. statics carry a wiring
 * diagnosis of the last failed read for task_measure's structured
 * records. Context: task_measure (every 60 s). On HW2 the pin is a
 * dummy (no DHT fitted) and every read times out in phase 1.
 * Upstream: task_measure; main (am2302_init). Downstream: gpio, ROM delay.
 * ============================================================= */

/* Protects the timing-critical bit-banging from scheduler/IRQ interruption. */
static portMUX_TYPE s_dht_mux = portMUX_INITIALIZER_UNLOCKED;

/* am2302_init — configure the data pin as open-drain I/O with pull-up, idle HIGH.
 *
 * Returns false if gpio_config fails (invalid pin).
 * Called by: main_init (INIT_STEP, src/main/main.c) with HAL_DHT_GPIO
 * Related: dht_read_raw
 */
bool am2302_init(gpio_num_t ePin)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << ePin),
        .mode         = GPIO_MODE_INPUT_OUTPUT_OD,   /* Open-Drain: 0=LOW, 1=Hi-Z */
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&cfg) != ESP_OK) return false;
    gpio_set_level(ePin, 1);                         /* Idle HIGH */
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "init (GPIO %d)", (int)ePin);
    return true;
}

/* Failure diagnosis of the last dht_read_raw (wiring debug): which handshake
 * phase timed out, and what the line idled at BEFORE the start pulse.
 *   phase 1: sensor never pulled LOW after start (no response at all)
 *   phase 2: response LOW never ended        (line stuck LOW)
 *   phase 3: response HIGH never ended       (preamble stuck HIGH)
 *   phase 4: bit LOW/HIGH timing broke mid-stream
 * idle 0 with a healthy pull-up means short / missing pull-up / sensor
 * holding the bus; idle 1 + phase 1 means the sensor simply doesn't answer
 * (power, wrong pin, dead sensor). */
static uint8_t  s_ucLastFailPhase;
static uint8_t  s_ucLastIdleLevel;
/* Phase-2 post-mortem: extra time (us) the line stayed LOW beyond the
 * timeout, capped at 20 ms; 20000 = never rose. ~0-200 us points at a weak
 * pull-up / cable RC, milliseconds at a capacitor (data wire on the sensor's
 * VCC pin, or an unpowered sensor feeding itself through the data line). */
static uint32_t s_ulLastLowExtraUs;

/* dht_read_raw — the single-wire handshake + 40-bit frame read.
 *
 * Reads 40 raw bits (5 bytes) from the AM2302. true = ok, false = timeout.
 * Sequence: record idle level; 2 ms LOW start pulse (ROM delay, outside the
 * critical section); enter critical section; wait for the sensor's response
 * LOW (phase 1, 200 us), its end (phase 2, 300 us), the preamble HIGH end
 * (phase 3); then 40 bits: wait out the 50-us LOW, sample after 40 us (HIGH =
 * 1), wait out a long HIGH (phase 4). Every timeout exits the critical section,
 * sets s_ucLastFailPhase and returns false; phase 2 additionally measures how
 * long the line stays LOW afterwards (s_ulLastLowExtraUs, up to 20 ms, OUTSIDE
 * the critical section). Worst case inside the critical section: ~40 x 400 us
 * = 16 ms if a sensor stalls mid-frame.
 * Called by: am2302_climate_read
 * Related: s_dht_mux, am2302_last_*_get
 */
static bool dht_read_raw(gpio_num_t ePin, uint8_t data[5])
{
    s_ucLastIdleLevel = (uint8_t)gpio_get_level(ePin);

    /* Start pulse: >=1 ms LOW. esp_rom_delay_us instead of vTaskDelay, because
     * pdMS_TO_TICKS(2) would yield 0 ticks at a 100 Hz tick rate. */
    gpio_set_level(ePin, 0);
    esp_rom_delay_us(2000);

    portENTER_CRITICAL(&s_dht_mux);

    gpio_set_level(ePin, 1);                 /* release, pull-up -> HIGH */

    int t = 0;
    while (gpio_get_level(ePin)) {            /* sensor pulls LOW after 20-40 us */
        if (++t > 200) { portEXIT_CRITICAL(&s_dht_mux); s_ucLastFailPhase = 1; return false; }
        esp_rom_delay_us(1);
    }
    t = 0;
    while (!gpio_get_level(ePin)) {           /* LOW->HIGH (~80 us) */
        if (++t > 300) {
            portEXIT_CRITICAL(&s_dht_mux);
            s_ucLastFailPhase = 2;
            /* Post-mortem OUTSIDE the critical section: how much longer
             * does the line stay LOW? (wiring diagnosis, see above) */
            uint32_t ulExtra = 0;
            while (!gpio_get_level(ePin) && ulExtra < 20000) {
                esp_rom_delay_us(10);
                ulExtra += 10;
            }
            s_ulLastLowExtraUs = ulExtra;
            return false;
        }
        esp_rom_delay_us(1);
    }
    t = 0;
    while (gpio_get_level(ePin)) {            /* HIGH->LOW, data start */
        if (++t > 300) { portEXIT_CRITICAL(&s_dht_mux); s_ucLastFailPhase = 3; return false; }
        esp_rom_delay_us(1);
    }

    memset(data, 0, 5);
    for (int i = 0; i < 40; i++) {
        t = 0;
        while (!gpio_get_level(ePin)) {       /* end of the ~50 us LOW phase */
            if (++t > 200) { portEXIT_CRITICAL(&s_dht_mux); s_ucLastFailPhase = 4; return false; }
            esp_rom_delay_us(1);
        }
        /* Sample after 40 us: HIGH -> bit 1 (70 us), already LOW -> bit 0 (28 us). */
        esp_rom_delay_us(40);
        if (gpio_get_level(ePin)) {
            data[i / 8] |= (uint8_t)(1 << (7 - (i % 8)));
            t = 0;
            while (gpio_get_level(ePin)) {     /* wait out the rest of the HIGH phase */
                if (++t > 200) { portEXIT_CRITICAL(&s_dht_mux); s_ucLastFailPhase = 4; return false; }
                esp_rom_delay_us(1);
            }
        }
    }

    portEXIT_CRITICAL(&s_dht_mux);
    s_ucLastFailPhase = 0;
    return true;
}

/* am2302_last_fail_phase_get / _idle_level_get / _low_extra_us_get — wiring
 * diagnosis of the LAST read (see the comment block above the statics).
 *
 * Plain reads of statics written by dht_read_raw in the same task.
 * Called by: climate_sensor_poll (src/device/task_measure.c) to fill the
 *            LOG_EVT_CLIMATE_FAIL / LOG_EVT_DHT_SCAN record args
 */
uint8_t  am2302_last_fail_phase_get(void)   { return s_ucLastFailPhase; }
uint8_t  am2302_last_idle_level_get(void)   { return s_ucLastIdleLevel; }
uint32_t am2302_last_low_extra_us_get(void) { return s_ulLastLowExtraUs; }

/* am2302_climate_read — one sensor read: frame, checksum, decode to °C / %RH.
 *
 * Humidity = bytes 0..1 / 10; temperature = bytes 2..3 (bit 15 = sign) / 10.
 * Logs timeout (with the diagnosis values) and checksum errors at DBG_LVL_LOW,
 * returns false; outputs are only written on success. Respect the sensor's
 * 2-s minimum interval between calls (task_measure polls every 60 s).
 * Called by: climate_sensor_poll (src/device/task_measure.c)
 * Calls: dht_read_raw
 * Related: DP_REF(Ambient_Temperature), DP_REF(Ambient_Humidity)
 */
bool am2302_climate_read(gpio_num_t ePin,
                         float *pflOutTemperatureC, float *pflOutHumidityPct)
{
    if (!pflOutTemperatureC || !pflOutHumidityPct) return false;

    uint8_t data[5];
    if (!dht_read_raw(ePin, data)) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "read error (timeout, GPIO %d, phase %u, idle %u, extra-low %u us)",
                (int)ePin, (unsigned)s_ucLastFailPhase,
                (unsigned)s_ucLastIdleLevel, (unsigned)s_ulLastLowExtraUs);
        return false;
    }

    uint8_t ucChecksum = data[0] + data[1] + data[2] + data[3];
    if (data[4] != ucChecksum) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "checksum error (expected 0x%02X, received 0x%02X)", ucChecksum, data[4]);
        return false;
    }

    *pflOutHumidityPct = (float)((data[0] << 8) | data[1]) * 0.1f;

    int16_t slRawTemp = (int16_t)(((data[2] & 0x7F) << 8) | data[3]);
    *pflOutTemperatureC = (float)slRawTemp * 0.1f;
    if (data[2] & 0x80) *pflOutTemperatureC = -*pflOutTemperatureC;

    logging(LOG_TARGET_AUTO, DBG_LVL_VERBOSE, TAG, "read %.1fC %.1f%%",
            *pflOutTemperatureC, *pflOutHumidityPct);
    return true;
}
