// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "pump_manager.h"
typedef struct {
    bool ret;
    int on_calls; uint32_t on_duration_s;
    int off_calls, restart_calls, mode_calls;
    pm_mode_t mode_last;
} pump_stub_t;
extern pump_stub_t g_pump;
