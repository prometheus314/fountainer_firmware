// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/command.c: protocol mapping (set_state/
 * turn_on_duration/restart/reboot/wd_fault) and execution against pump
 * and system stubs. Checks argument passing (duration_steps * 30 s),
 * result fields (bRelayOn from the HAL, bIsAuto only for Auto, bOk) and the
 * reboot sequence (relay off BEFORE the deferred restart).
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
    TCHECK(!command_protocol_map("set_state", "on", 0, &c), "map: target_state is case-sensitive");
    TCHECK(!command_protocol_map("set_state", NULL, 0, &c), "map: missing target_state");
    TCHECK(strstr(g_stub.log_last, "unknown target_state") != NULL, "map: log names the error");
    TCHECK(command_protocol_map("turn_on_duration", NULL, 7, &c) && c.eId == CMD_RELAY_ON_DURATION && c.ulArg == 7,
           "map turn_on_duration carries steps");
    TCHECK(command_protocol_map("restart", "Whatever", 0, &c) && c.eId == CMD_RESTART, "map restart ignores target");
    TCHECK(command_protocol_map("reboot", NULL, 0, &c) && c.eId == CMD_REBOOT, "map reboot");
    TCHECK(command_protocol_map("wd_fault", NULL, 5, &c) && c.eId == CMD_WD_FAULT && c.ulArg == 5, "map wd_fault");
    TCHECK(!command_protocol_map("explode", NULL, 0, &c), "map: unknown command");
    TCHECK(!command_protocol_map(NULL, NULL, 0, &c), "map: NULL command");
    TCHECK(!command_protocol_map("reboot", NULL, 0, NULL), "map: NULL output");
}

static void test_execute(void)
{
    command_result_t r;
    reset();
    TCHECK(command_init(), "command_init");

    command_t c = { CMD_RELAY_ON, 0 };
    g_stub.relay_state = true;
    TCHECK(command_execute(&c, &r) && g_pump.on_calls == 1 && g_pump.on_duration_s == 0, "On -> pump_request_on(0)");
    TCHECK(r.bOk && r.bRelayOn && !r.bIsAuto, "On: result ok/relay=1/auto=0");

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

    /* A refusal by the pump is passed through. */
    g_pump.ret = false;
    c = (command_t){ CMD_RELAY_ON, 0 };
    TCHECK(!command_execute(&c, &r) && !r.bOk, "pump refuses -> false/bOk=0");
    g_pump.ret = true;

    /* HAL error when reading the relay: bRelayOn stays false. */
    g_stub.relay_get_ret = false; g_stub.relay_state = true;
    TCHECK(command_execute(&c, &r) && !r.bRelayOn, "hal_relay_get fails -> bRelayOn=0");
    g_stub.relay_get_ret = true;

    /* Reboot: relay off immediately, then deferred restart (800 ms). */
    int off_before = g_pump.off_calls;
    c = (command_t){ CMD_REBOOT, 0 };
    TCHECK(command_execute(&c, &r) && g_pump.off_calls == off_before + 1, "reboot: pump_request_off first");
    TCHECK(g_stub.reboot_calls == 1 && g_stub.reboot_delay_ms == 800, "reboot: system_reboot_deferred(800)");
    g_stub.reboot_ret = false;
    TCHECK(!command_execute(&c, &r), "reboot: reboot scheduler error is reported");
    g_stub.reboot_ret = true;

    c = (command_t){ CMD_WD_FAULT, 12 };
    TCHECK(command_execute(&c, &r) && g_stub.block_calls == 1 && g_stub.block_s == 12, "wd_fault: measurement cycle blocked 12 s");

    c = (command_t){ (command_id_t)99, 0 };
    TCHECK(!command_execute(&c, &r), "unknown id -> false");
    TCHECK(!command_execute(NULL, &r), "NULL command -> false");
    c = (command_t){ CMD_RELAY_OFF, 0 };
    TCHECK(command_execute(&c, NULL), "NULL result allowed");
}

int main(void)
{
    reset();
    test_map();
    test_execute();
    return tcheck_summary("command");
}
