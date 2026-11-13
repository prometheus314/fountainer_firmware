// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/status_led.c: no-op on boards without LED pins,
 * the 5-s power-up display (state changes are remembered and applied after
 * it), green = steady while the session is up, green blinks while the relay
 * is on (priority over the session), and the race between a blink callback
 * that was already dispatched and the timer stop. The LEDs are active low.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "tcheck.h"
#include "status_led.h"
#include "hal.h"
#include "debug.h"
#include "esp_timer.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 1000000;

#define RED   GPIO_NUM_15
#define GREEN GPIO_NUM_16

/* ---- mock timers ---------------------------------------------------------- */
struct mock_esp_timer { esp_timer_cb_t cb; void *arg; bool bActive, bPeriodic; uint64_t ullUs; int slStarts, slStops; };
static struct mock_esp_timer s_astTimers[4];
static int s_slTimers, s_slCreateFailAt = -1;
static struct mock_esp_timer *s_pstBoot, *s_pstBlink;

esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out)
{
    if (s_slTimers == s_slCreateFailAt) return ESP_ERR_NO_MEM;
    struct mock_esp_timer *t = &s_astTimers[s_slTimers++];
    memset(t, 0, sizeof *t);
    t->cb = a->callback; t->arg = a->arg;
    if (!strcmp(a->name, "led_boot"))  s_pstBoot = t;
    if (!strcmp(a->name, "led_blink")) s_pstBlink = t;
    *out = t;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t us)
{ if (!h || h->bActive) return ESP_ERR_INVALID_STATE; h->bActive = true; h->bPeriodic = false; h->ullUs = us; h->slStarts++; return ESP_OK; }
esp_err_t esp_timer_start_periodic(esp_timer_handle_t h, uint64_t us)
{ if (!h || h->bActive) return ESP_ERR_INVALID_STATE; h->bActive = true; h->bPeriodic = true; h->ullUs = us; h->slStarts++; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t h)
{ if (!h || !h->bActive) return ESP_ERR_INVALID_STATE; h->bActive = false; h->slStops++; return ESP_OK; }
bool esp_timer_is_active(esp_timer_handle_t h) { return h && h->bActive; }

/* Fire a timer the way the esp_timer task would. */
static void fire(struct mock_esp_timer *t) { if (!t->bPeriodic) t->bActive = false; t->cb(t->arg); }

/* ---- mock GPIO: level and direction per pin ------------------------------ */
static int  s_aslLevel[49];
static bool s_abOutput[49];
static int  s_slWritesBeforeOutput;      /* level set before the direction switch */
esp_err_t gpio_reset_pin(gpio_num_t p) { s_abOutput[p] = false; s_aslLevel[p] = -1; return ESP_OK; }
esp_err_t gpio_set_direction(gpio_num_t p, gpio_mode_t m) { s_abOutput[p] = (m == GPIO_MODE_OUTPUT); return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t p, uint32_t l)
{ if (!s_abOutput[p]) s_slWritesBeforeOutput++; s_aslLevel[p] = (int)l; return ESP_OK; }
int gpio_get_level(gpio_num_t p) { return s_aslLevel[p]; }
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
#define LIT(pin)  (s_aslLevel[pin] == 0)        /* active low */

/* ---- board ---------------------------------------------------------------- */
static hal_pins_t s_stPins = { .eLedRed = GPIO_NUM_NC, .eLedGreen = GPIO_NUM_NC };
const hal_pins_t *hal_pins(void) { return &s_stPins; }

void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line; (void)fmt;
    if (g_mock_crit_depth != 0) { printf("FAIL logging inside a critical section\n"); exit(1); }
}

int main(void)
{
    /* ---- board without LEDs (devkit): everything is a no-op ------------- */
    TCHECK(status_led_init() && s_slTimers == 0, "no LED pins: init ok, no timers");
    status_led_comm_active(true);
    status_led_relay_active(true);
    status_led_relay_active(false);
    TCHECK(s_slTimers == 0 && g_mock_crit_depth == 0, "no LED pins: calls are no-ops");

    /* ---- timer creation failure ------------------------------------------ */
    s_stPins.eLedRed = RED; s_stPins.eLedGreen = GREEN;
    s_slCreateFailAt = 1;
    TCHECK(!status_led_init(), "timer creation failure reported");
    s_slCreateFailAt = -1; s_slTimers = 0; s_slWritesBeforeOutput = 0;

    /* ---- power-up display ------------------------------------------------- */
    TCHECK(status_led_init() && LIT(RED) && LIT(GREEN), "init: both LEDs lit");
    TCHECK(s_abOutput[RED] && s_abOutput[GREEN] && s_slWritesBeforeOutput == 2,
           "level written before the direction switch (no off glitch)");
    TCHECK(s_pstBoot && s_pstBoot->bActive && !s_pstBoot->bPeriodic && s_pstBoot->ullUs == 5000000,
           "5-s one-shot boot timer armed");
    TCHECK(s_pstBlink && !s_pstBlink->bActive, "blink timer created, idle");

    status_led_comm_active(true);
    status_led_relay_active(true);
    TCHECK(LIT(RED) && LIT(GREEN) && !s_pstBlink->bActive, "during the boot display nothing changes");
    status_led_relay_active(false);

    fire(s_pstBoot);
    TCHECK(!LIT(RED) && LIT(GREEN) && !s_pstBlink->bActive, "boot display done: red off, green = session (remembered)");
    TCHECK(g_mock_crit_depth == 0, "critical sections balanced");

    /* ---- session state ---------------------------------------------------- */
    status_led_comm_active(false);
    TCHECK(!LIT(GREEN), "session lost: green off");
    status_led_comm_active(true);
    TCHECK(LIT(GREEN), "session up: green steady");

    /* ---- relay: blink with priority --------------------------------------- */
    status_led_relay_active(true);
    TCHECK(s_pstBlink->bActive && s_pstBlink->bPeriodic && s_pstBlink->ullUs == 500000 && LIT(GREEN),
           "relay on: 500-ms blink timer, first half lit");
    status_led_relay_active(true);
    TCHECK(s_pstBlink->slStarts == 1, "relay on again (every pump cycle): timer not restarted");
    fire(s_pstBlink);
    TCHECK(!LIT(GREEN), "blink: off after 500 ms");
    fire(s_pstBlink);
    TCHECK(LIT(GREEN), "blink: on after 1 s");
    status_led_comm_active(false);
    TCHECK(s_pstBlink->bActive && s_pstBlink->slStarts == 1, "session change while blinking keeps the blink running");
    fire(s_pstBlink);
    TCHECK(!LIT(GREEN), "blink continues");

    /* ---- relay off: steady session level, late callback must not toggle -- */
    status_led_relay_active(false);
    TCHECK(!s_pstBlink->bActive && !LIT(GREEN), "relay off without session: timer stopped, green off");
    s_pstBlink->cb(s_pstBlink->arg);            /* callback that was already dispatched */
    TCHECK(!LIT(GREEN), "late blink callback after the stop leaves green off");

    status_led_comm_active(true);
    status_led_relay_active(true);
    fire(s_pstBlink);                           /* blink phase: off */
    TCHECK(!LIT(GREEN), "precondition: blinking, currently off");
    status_led_relay_active(false);
    TCHECK(LIT(GREEN), "relay off with session: green steady on");
    s_pstBlink->cb(s_pstBlink->arg);
    s_pstBlink->cb(s_pstBlink->arg);
    TCHECK(LIT(GREEN), "late blink callbacks after the stop leave green steady on");

    /* blink restarts lit on the next relay-on */
    status_led_relay_active(true);
    TCHECK(s_pstBlink->bActive && LIT(GREEN) && s_pstBlink->slStarts == 3, "next relay-on: blink restarts lit");
    fire(s_pstBlink);
    TCHECK(!LIT(GREEN), "and toggles again");
    status_led_relay_active(false);

    TCHECK(!LIT(RED), "red stays off after the boot display");
    TCHECK(g_mock_crit_depth == 0, "critical sections balanced at the end");
    return tcheck_summary("status_led");
}
