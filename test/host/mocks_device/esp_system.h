// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: the shared esp_system.h plus esp_restart (defined by the test;
 * unlike the real one it returns, so the caller's sequence can be checked).
 */
#pragma once
#include "../mocks/esp_system.h"

void esp_restart(void);
