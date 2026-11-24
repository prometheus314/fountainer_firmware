// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Mock-Implementierung von script_runner.h, siehe script_runner_mock.h. */
#include "script_runner_mock.h"

#include <string.h>


runner_mock_t g_runner_mock;

void runner_mock_reset(void) { memset(&g_runner_mock, 0, sizeof g_runner_mock); }

bool script_runner_start(const char *body, size_t len, char *err, size_t errcap)
{
    g_runner_mock.starts++;
    size_t n = len < sizeof g_runner_mock.last_body - 1 ? len : sizeof g_runner_mock.last_body - 1;
    memcpy(g_runner_mock.last_body, body, n);
    g_runner_mock.last_body[n] = '\0';
    if (strstr(g_runner_mock.last_body, "SYNTAX")) {
        if (err && errcap) { strncpy(err, "SyntaxError: mock (line 1)", errcap - 1); err[errcap - 1] = '\0'; }
        return false;
    }
    g_runner_mock.running = true;
    return true;
}

bool script_runner_stop(uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (g_runner_mock.running) g_runner_mock.stops++;
    g_runner_mock.running = false;
    return true;
}

bool script_runner_running(void) { return g_runner_mock.running; }

void script_runner_fault_hook_set(void (*cb)(const char *err)) { g_runner_mock.fault_cb = cb; }


void runner_mock_fault(const char *err)
{
    g_runner_mock.running = false;
    if (g_runner_mock.fault_cb) g_runner_mock.fault_cb(err);
}
