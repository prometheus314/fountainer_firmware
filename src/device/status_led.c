// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "status_led.h"
#include "hal.h"
#include "debug.h"

#include "freertos/FreeRTOS.h"
#include "driver/gpio.h"
#include "esp_timer.h"

#define TAG "status_led"

#define LED_BOOT_SHOW_US   (5 * 1000 * 1000)  /* beide LEDs an nach Power-up */
#define LED_BLINK_HALF_US  (500 * 1000)       /* Sekundentakt: 500 ms an/aus */

/* ACTIVE LOW: 3V3 -> Vorwiderstand -> LED -> GPIO. */
#define LED_ON  0
#define LED_OFF 1

static bool               s_bPresent;      /* Board hat LED-Pins            */
static volatile bool      s_bBootPhase;    /* 5-s-Anzeige laeuft noch       */
static volatile bool      s_bCommActive;   /* Session zum Server steht      */
static volatile bool      s_bRelayOn;      /* SSR-Ausgang geschaltet        */
static volatile bool      s_bBlinkLevel;   /* aktueller Blink-Pegel gruen   */
static esp_timer_handle_t s_hBootTimer;    /* One-Shot, 5 s                 */
static esp_timer_handle_t s_hBlinkTimer;   /* periodisch, 500 ms            */
/* Schuetzt die LED-Zustandsuebergaenge zwischen Pump-Task (relay), Event-
 * Dispatch-Task (comm) und esp_timer-Task (Callbacks). */
static portMUX_TYPE       s_stLock = portMUX_INITIALIZER_UNLOCKED;

/* led_set — drive one ACTIVE-LOW LED pin (true = lit).
 *
 * Called by: green_apply_locked, blink_timer_cb, boot_timer_cb
 */
static void led_set(gpio_num_t ePin, bool bOn)
{
    gpio_set_level(ePin, bOn ? LED_ON : LED_OFF);
}

/* Gruen-Logik (Prioritaet absteigend), Aufrufer haelt s_stLock:
 *   1. Boot-Anzeige (5 s)          -> an (macht boot_timer_cb)
 *   2. SSR geschaltet              -> blinkt im Sekundentakt
 *   3. Server-Session steht        -> Dauerlicht
 *   4. sonst                       -> aus */
/* green_apply_locked — recompute the green LED from the three state flags.
 *
 * Relay on: start the 500-ms blink timer if not already running (first half
 * = lit). Relay off: stop the blink timer and show the session state as a
 * steady level. Does nothing during the 5-s boot display (boot_timer_cb
 * re-applies the remembered state afterwards). Caller holds s_stLock; note
 * that esp_timer_start/stop are called from inside the spinlock.
 * Called by: status_led_comm_active, status_led_relay_active, boot_timer_cb
 * Calls: esp_timer_is_active/start_periodic/stop, led_set
 * Related: s_bBootPhase, s_bRelayOn, s_bCommActive, s_hBlinkTimer
 */
static void green_apply_locked(void)
{
    if (s_bBootPhase) return;                 /* Boot-Anzeige hat Vorrang */
    if (s_bRelayOn) {
        if (!esp_timer_is_active(s_hBlinkTimer)) {
            s_bBlinkLevel = true;
            led_set(hal_pins()->eLedGreen, true);
            esp_timer_start_periodic(s_hBlinkTimer, LED_BLINK_HALF_US);
        }
    } else {
        esp_timer_stop(s_hBlinkTimer);
        led_set(hal_pins()->eLedGreen, s_bCommActive);
    }
}

/* blink_timer_cb — toggle the green LED every 500 ms while the SSR is on.
 *
 * Runs in the esp_timer task; takes s_stLock.
 * Called by: esp_timer (s_hBlinkTimer, started in green_apply_locked)
 */
static void blink_timer_cb(void *pvArg)
{
    (void)pvArg;
    taskENTER_CRITICAL(&s_stLock);
    /* A callback already dispatched when green_apply_locked stopped the timer
     * must not toggle any more: it would overwrite the steady session level
     * that was just applied (wrong LED state until the next change). */
    if (s_bRelayOn && !s_bBootPhase) {
        s_bBlinkLevel = !s_bBlinkLevel;
        led_set(hal_pins()->eLedGreen, s_bBlinkLevel);
    }
    taskEXIT_CRITICAL(&s_stLock);
}

/* boot_timer_cb — end of the 5-s power-up display: both LEDs off, then apply
 * the session/relay state remembered meanwhile.
 *
 * Runs in the esp_timer task; takes s_stLock. The logging() call happens
 * after the critical section.
 * Called by: esp_timer (s_hBootTimer one-shot, armed in status_led_init)
 * Calls: led_set, green_apply_locked
 */
static void boot_timer_cb(void *pvArg)
{
    (void)pvArg;
    taskENTER_CRITICAL(&s_stLock);
    s_bBootPhase = false;
    led_set(hal_pins()->eLedRed, false);
    led_set(hal_pins()->eLedGreen, false);
    green_apply_locked();                     /* gemerkten Zustand anwenden */
    taskEXIT_CRITICAL(&s_stLock);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "boot display done");
}

/* status_led_init — detect LED pins, light both, arm the 5-s boot timer.
 *
 * Boards without LED pins (devkit): s_bPresent=false, returns true, every
 * later call is a no-op. Level is set BEFORE the direction switch to avoid
 * an off-glitch. Creates both esp_timers; false only if that fails.
 * Called by: hal_setup (src/device/hal.c)
 * Calls: hal_pins, esp_timer_create, esp_timer_start_once
 * Related: boot_timer_cb, s_bPresent
 */
bool status_led_init(void)
{
    const hal_pins_t *pstPins = hal_pins();
    s_bPresent = (pstPins->eLedRed != GPIO_NUM_NC &&
                  pstPins->eLedGreen != GPIO_NUM_NC);
    if (!s_bPresent) return true;             /* Devkit: keine Status-LEDs */

    const gpio_num_t aePins[] = { pstPins->eLedRed, pstPins->eLedGreen };
    for (size_t i = 0; i < 2; i++) {
        gpio_reset_pin(aePins[i]);
        /* Pegel VOR der Richtungsumschaltung setzen — kein Aus-Glitch. */
        gpio_set_level(aePins[i], LED_ON);
        gpio_set_direction(aePins[i], GPIO_MODE_OUTPUT);
    }
    s_bBootPhase = true;

    const esp_timer_create_args_t stBoot = {
        .callback = boot_timer_cb, .name = "led_boot",
    };
    const esp_timer_create_args_t stBlink = {
        .callback = blink_timer_cb, .name = "led_blink",
    };
    if (esp_timer_create(&stBoot, &s_hBootTimer) != ESP_OK ||
        esp_timer_create(&stBlink, &s_hBlinkTimer) != ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "timer create failed");
        return false;
    }
    esp_timer_start_once(s_hBootTimer, LED_BOOT_SHOW_US);
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "init: boot display 5 s (red=IO%d green=IO%d)",
            (int)pstPins->eLedRed, (int)pstPins->eLedGreen);
    return true;
}

/* status_led_comm_active — set the "server session up" flag and re-apply.
 *
 * Runs in the event-manager dispatch task; takes s_stLock.
 * Called by: glue_status_led (src/main/main.c) on EVT_SESSION_READY (true),
 *            EVT_SESSION_LOST / EVT_WLAN_DISCONNECTED (false)
 * Calls: green_apply_locked
 */
void status_led_comm_active(bool bActive)
{
    if (!s_bPresent) return;
    taskENTER_CRITICAL(&s_stLock);
    s_bCommActive = bActive;
    green_apply_locked();
    taskEXIT_CRITICAL(&s_stLock);
}

/* status_led_relay_active — set the "SSR switched" flag (edge-filtered) and
 * re-apply.
 *
 * Runs in the pump task (via hal_relay_set, every 200 ms) and from main's
 * pre-reboot path; the early-out on an unchanged state is lock-free.
 * Called by: hal_relay_set (src/device/hal.c)
 * Calls: green_apply_locked
 */
void status_led_relay_active(bool bOn)
{
    /* Idempotent und billig: hal_relay_set ruft dies in jedem Pump-Zyklus. */
    if (!s_bPresent || bOn == s_bRelayOn) return;
    taskENTER_CRITICAL(&s_stLock);
    s_bRelayOn = bOn;
    green_apply_locked();
    taskEXIT_CRITICAL(&s_stLock);
}
