// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Additional host test of src/device/command.c: the duration conversion of
 * turn_on_duration at the 32-bit limits (steps x 30 s must saturate, never
 * wrap to a short or "unlimited" duration), NULL handling and the result
 * fields when the relay state cannot be read. Uses the shared stubs.
 */
#include <string.h>
#include "tcheck.h"
#include "command.h"
#include "stubs_common.h"
#include "stubs_pump.h"

static uint32_t duration_for(uint32_t ulSteps)
{
    command_t c;
    g_pump.on_calls = 0; g_pump.on_duration_s = 0xDEADBEEFu;
    if (!command_protocol_map("turn_on_duration", NULL, ulSteps, &c)) return 0xDEADBEEFu;
    command_execute(&c, NULL);
    return g_pump.on_calls == 1 ? g_pump.on_duration_s : 0xDEADBEEFu;
}

int main(void)
{
    stub_reset();
    g_pump.ret = true;

    TCHECK(duration_for(1) == 30 && duration_for(30) == 900, "steps x 30 s (1 -> 30, 30 -> 900)");
    TCHECK(duration_for(143165576u) == 4294967280u, "largest exact product (143165576 steps)");
    TCHECK(duration_for(143165577u) == UINT32_MAX, "143165577 steps saturate (would wrap to 14 s): %u",
           (unsigned)duration_for(143165577u));
    TCHECK(duration_for(0x80000000u) == UINT32_MAX, "2^31 steps saturate (would wrap to 0 = unlimited): %u",
           (unsigned)duration_for(0x80000000u));
    TCHECK(duration_for(UINT32_MAX) == UINT32_MAX, "UINT32_MAX steps saturate");
    TCHECK(duration_for(0) == 0, "0 steps are passed on as 0 (the pump manager treats 0 as unlimited)");

    command_t c = { CMD_RELAY_ON, 0 };
    command_result_t r;
    TCHECK(!command_execute(NULL, &r), "NULL command refused");
    TCHECK(!command_protocol_map(NULL, "On", 0, &c) && !command_protocol_map("restart", NULL, 0, NULL),
           "map: NULL command / NULL output refused");

    /* relay state unreadable: result still filled, bRelayOn stays false */
    g_stub.relay_state = true; g_stub.relay_get_ret = false;
    memset(&r, 0xFF, sizeof r);
    c = (command_t){ CMD_RELAY_ON, 0 };
    TCHECK(command_execute(&c, &r) && r.bOk && !r.bRelayOn && !r.bIsAuto, "relay unreadable: bRelayOn false");
    g_stub.relay_get_ret = true;
    TCHECK(command_execute(&c, &r) && r.bRelayOn, "relay readable: state reported");

    /* unknown id */
    c = (command_t){ (command_id_t)99, 0 };
    TCHECK(!command_execute(&c, &r) && !r.bOk, "unknown command id -> not ok");

    /* reboot: pump off first, refusal of the reboot task is reported */
    g_pump.off_calls = 0; g_stub.reboot_ret = false;
    c = (command_t){ CMD_REBOOT, 0 };
    TCHECK(!command_execute(&c, &r) && g_pump.off_calls == 1 && g_stub.reboot_calls == 1,
           "reboot task not created: command reports failure, pump was still switched off");
    return tcheck_summary("command_edge");
}
