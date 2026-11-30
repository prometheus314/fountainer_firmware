// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * On-target self-test. Only built in with
 * -DFW_SELFTEST=1 (platformio.ini env esp32s3_test); in every other
 * environment selftest_run() is an empty inline macro and the code is not
 * in the image. Runs once in main_init after command_init, BEFORE
 * CANopen/WLAN, and prints greppable lines to the serial console:
 *   SELFTEST FAIL <file:line> <text>        per failed check
 *   SELFTEST <suite>: <n> checks, <f> failed
 *   SELFTEST PASS | SELFTEST FAIL            overall result (last line)
 * build.sh flashes the test environment to the board on USB and evaluates
 * the last line with tools/selftest_monitor.py.
 */
#pragma once
#include <stdbool.h>

#if FW_SELFTEST
bool selftest_run(void);          /* true = all checks passed */
#else
#define selftest_run() (true)
#endif
