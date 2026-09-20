// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>

/* =============================================================
 * status_led — die beiden Konfigurations-LEDs der 24V-Platine
 * (D6 rot = IO15, D5 gruen = IO16, beide ACTIVE LOW: Anode ueber
 * Vorwiderstand an 3V3, Kathode am GPIO).
 *
 * Verhalten (Anforderung Bring-up Rev. 1):
 *   - Einschalten: rot + gruen leuchten 5 s (esp_timer-One-Shot),
 *     dann aus.
 *   - SSR-Ausgang geschaltet: gruen blinkt im Sekundentakt.
 *   - Sonst: gruen leuchtet DURCHGEHEND, solange die
 *     Server-Kommunikation aktiv ist (Session aufgebaut); aus ohne
 *     Session.
 *
 * Auf Boards ohne LED-Pins (hal_pins()->eLed* == GPIO_NUM_NC, d. h.
 * Devkit HW1.x) sind alle Funktionen wirkungsfreie No-Ops.
 * ============================================================= */

/* Aus hal_setup() aufgerufen. true auch auf Boards ohne LEDs. */
bool status_led_init(void);

/* Kommunikationsstatus setzen (main-Glue aus EVT_SESSION_READY/
 * EVT_SESSION_LOST/EVT_WLAN_DISCONNECTED). Waehrend der 5-s-Boot-
 * Anzeige wird der Zustand nur gemerkt und danach angewendet.
 * Thread-sicher (Event-Dispatch- vs. esp_timer-Task). */
void status_led_comm_active(bool bActive);

/* SSR-/Relaiszustand setzen (aus hal_relay_set; idempotent, wird in
 * jedem Pump-Zyklus aufgerufen). Relais an -> gruen blinkt, Vorrang
 * vor dem Dauerlicht der Session-Anzeige. */
void status_led_relay_active(bool bOn);
