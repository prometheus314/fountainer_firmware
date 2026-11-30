// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock for script_runner.h (the real runner is a FreeRTOS task):
 * start() succeeds synchronously unless the body contains "SYNTAX" (then
 * "SyntaxError: mock"). runner_mock_fault() simulates a tick() exception
 * as the task reports it after its exit. */
#pragma once
#include <stdbool.h>
#include "script_runner.h"

typedef struct {
    bool  running;
    int   starts, stops;
    char  last_body[160];
    void (*fault_cb)(const char *err);
} runner_mock_t;

extern runner_mock_t g_runner_mock;

void runner_mock_reset(void);
void runner_mock_fault(const char *err);
