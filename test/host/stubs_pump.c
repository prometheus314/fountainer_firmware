// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Pumpen-Stubs fuer test_command.c (pump_task.c wird dort NICHT gelinkt). */
#include "stubs_pump.h"
pump_stub_t g_pump;
bool pump_request_on(uint32_t s)   { g_pump.on_calls++; g_pump.on_duration_s = s; return g_pump.ret; }
bool pump_request_off(void)        { g_pump.off_calls++; return g_pump.ret; }
bool pump_request_restart(void)    { g_pump.restart_calls++; return g_pump.ret; }
bool pump_mode_set(pm_mode_t m)    { g_pump.mode_calls++; g_pump.mode_last = m; return g_pump.ret; }
