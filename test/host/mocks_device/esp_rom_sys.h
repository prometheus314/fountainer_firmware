// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: ROM busy-wait. Defined by the test (usually advances a mock
 * microsecond clock so bit-banged protocols can be simulated).
 */
#pragma once
#include <stdint.h>

void esp_rom_delay_us(uint32_t ulUs);
