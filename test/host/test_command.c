// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test von src/device/command.c: Protokoll-Mapping (set_state/
 * turn_on_duration/restart/reboot/wd_fault) und Ausfuehrung gegen Pumpen-
 * und System-Stubs. Prueft Argument-Weitergabe (duration_steps * 30 s),
 * Ergebnisfelder (bRelayOn aus HAL, bIsAuto nur bei Auto, bOk) und die
 * Reboot-Sequenz (Relais aus VOR dem verzoegerten Neustart).
 */
#include <string.h>
#include "tcheck.h"
#include "command.h"
#include "stubs_common.h"
#include "stubs_pump.h"

static void reset(void) { stub_reset(); memset(&g_pump, 0, sizeof g_pump); g_pump.ret = true; }

static void test_map(void)
{
    command_t c;
    TCHECK(command_protocol_map("set_state", "On", 0, &c) && c.eId == CMD_RELAY_ON, "map set_state On");
    TCHECK(command_protocol_map("set_state", "Off", 0, &c) && c.eId == CMD_RELAY_OFF, "map set_state Off");
    TCHECK(command_protocol_map("set_state", "Auto", 0, &c) && c.eId == CMD_AUTO, "map set_state Auto");
    TCHECK(command_protocol_map("set_state", "Manual", 0, &c) && c.eId == CMD_MANUAL, "map set_state Manual");
    TCHECK(!command_protocol_map("set_state", "on", 0, &c), "map: target_state ist case-sensitiv");
    TCHECK(!command_protocol_map("set_state", NULL, 0, &c), "map: fehlender target_state");
    TCHECK(strstr(g_stub.log_last, "unbekannter target_state") != NULL, "map: Log nennt den Fehler");
    TCHECK(command_protocol_map("turn_on_duration", NULL, 7, &c) && c.eId == CMD_RELAY_ON_DURATION && c.ulArg == 7,
           "map turn_on_duration traegt steps");
    TCHECK(command_protocol_map("restart", "Egal", 0, &c) && c.eId == CMD_RESTART, "map restart ignoriert target");
    TCHECK(command_protocol_map("reboot", NULL, 0, &c) && c.eId == CMD_REBOOT, "map reboot");
    TCHECK(command_protocol_map("wd_fault", NULL, 5, &c) && c.eId == CMD_WD_FAULT && c.ulArg == 5, "map wd_fault");
    TCHECK(!command_protocol_map("explode", NULL, 0, &c), "map: unbekanntes Kommando");
    TCHECK(!command_protocol_map(NULL, NULL, 0, &c), "map: NULL-Kommando");
    TCHECK(!command_protocol_map("reboot", NULL, 0, NULL), "map: NULL-Ausgabe");
}

static void test_execute(void)
{
    command_result_t r;
    reset();
    TCHECK(command_init(), "command_init");

    command_t c = { CMD_RELAY_ON, 0 };
    g_stub.relay_state = true;
    TCHECK(command_execute(&c, &r) && g_pump.on_calls == 1 && g_pump.on_duration_s == 0, "On -> pump_request_on(0)");
    TCHECK(r.bOk && r.bRelayOn && !r.bIsAuto, "On: Ergebnis ok/relay=1/auto=0");

    c = (command_t){ CMD_RELAY_ON_DURATION, 3 };
    TCHECK(command_execute(&c, &r) && g_pump.on_duration_s == 90, "turn_on_duration: 3 steps -> 90 s");

    c = (command_t){ CMD_RELAY_OFF, 0 };
    g_stub.relay_state = false;
    TCHECK(command_execute(&c, &r) && g_pump.off_calls == 1 && !r.bRelayOn, "Off -> pump_request_off, relay=0");

    c = (command_t){ CMD_AUTO, 0 };
    TCHECK(command_execute(&c, &r) && g_pump.mode_last == PM_MODE_AUTO && r.bIsAuto, "Auto -> mode AUTO, bIsAuto");
    c = (command_t){ CMD_MANUAL, 0 };
    TCHECK(command_execute(&c, &r) && g_pump.mode_last == PM_MODE_MANUAL && !r.bIsAuto, "Manual -> mode MANUAL");
    c = (command_t){ CMD_RESTART, 0 };
    TCHECK(command_execute(&c, &r) && g_pump.restart_calls == 1, "restart -> pump_request_restart");

    /* Ablehnung der Pumpe wird durchgereicht. */
    g_pump.ret = false;
    c = (command_t){ CMD_RELAY_ON, 0 };
    TCHECK(!command_execute(&c, &r) && !r.bOk, "Pumpe lehnt ab -> false/bOk=0");
    g_pump.ret = true;

    /* HAL-Fehler beim Relais-Lesen: bRelayOn bleibt false. */
    g_stub.relay_get_ret = false; g_stub.relay_state = true;
    TCHECK(command_execute(&c, &r) && !r.bRelayOn, "hal_relay_get scheitert -> bRelayOn=0");
    g_stub.relay_get_ret = true;

    /* Reboot: Relais sofort aus, dann verzoegerter Neustart (800 ms). */
    int off_before = g_pump.off_calls;
    c = (command_t){ CMD_REBOOT, 0 };
    TCHECK(command_execute(&c, &r) && g_pump.off_calls == off_before + 1, "reboot: pump_request_off zuerst");
    TCHECK(g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 800, "reboot: system_reboot_deferred(800)");
    g_stub.reboot_ret = false;
    TCHECK(!command_execute(&c, &r), "reboot: Fehler des Reboot-Schedulers wird gemeldet");
    g_stub.reboot_ret = true;

    c = (command_t){ CMD_WD_FAULT, 12 };
    TCHECK(command_execute(&c, &r) && g_stub.block_calls == 1 && g_stub.block_s == 12, "wd_fault: Messzyklus 12 s blockiert");

    c = (command_t){ (command_id_t)99, 0 };
    TCHECK(!command_execute(&c, &r), "unbekannte Id -> false");
    TCHECK(!command_execute(NULL, &r), "NULL-Kommando -> false");
    c = (command_t){ CMD_RELAY_OFF, 0 };
    TCHECK(command_execute(&c, NULL), "NULL-Ergebnis erlaubt");
}

int main(void)
{
    reset();
    test_map();
    test_execute();
    return tcheck_summary("command");
}
