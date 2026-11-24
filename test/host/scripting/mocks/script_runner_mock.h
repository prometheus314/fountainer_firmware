// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock fuer script_runner.h (der echte Runner ist ein FreeRTOS-
 * Task): start() gelingt synchron, ausser der Body enthaelt "SYNTAX" (dann
 * "SyntaxError: mock"). runner_mock_fault() simuliert eine tick()-Exception
 * wie der Task sie nach seinem Exit meldet. */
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
