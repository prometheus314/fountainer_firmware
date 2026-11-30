// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>

/* =============================================================
 * status_led - the two configuration LEDs of the 24 V board
 * (D6 red = IO15, D5 green = IO16, both ACTIVE LOW: anode via a
 * series resistor to 3V3, cathode at the GPIO).
 *
 * Behaviour (bring-up requirement, rev. 1):
 *   - Power-up: red + green lit for 5 s (esp_timer one-shot),
 *     then off.
 *   - SSR output switched: green blinks once per second.
 *   - Otherwise: green is lit STEADILY while the server
 *     communication is active (session established); off without
 *     a session.
 *
 * Without LED pins in the pin map (hal_pins()->eLed* == GPIO_NUM_NC) all
 * functions are no-ops.
 * ============================================================= */

/* Called from hal_setup(). true also on boards without LEDs. */
bool status_led_init(void);

/* Set the communication state (main glue on EVT_SESSION_READY/
 * EVT_SESSION_LOST/EVT_WLAN_DISCONNECTED). During the 5 s boot
 * display the state is only remembered and applied afterwards.
 * Thread-safe (event dispatch vs. esp_timer task). */
void status_led_comm_active(bool bActive);

/* Set the SSR/relay state (from hal_relay_set; idempotent, called in
 * every pump cycle). Relay on -> green blinks, which takes priority
 * over the steady session indication. */
void status_led_relay_active(bool bOn);
