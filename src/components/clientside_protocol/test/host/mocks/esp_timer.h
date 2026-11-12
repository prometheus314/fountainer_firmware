// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host stand-in for esp_timer.h (test/host only). The test provides the clock. */
#pragma once

#include <stdint.h>

int64_t esp_timer_get_time(void);   /* microseconds since "boot" */
