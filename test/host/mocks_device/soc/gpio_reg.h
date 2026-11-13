// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: the four GPIO set/clear register "addresses" used by the WS2812
 * blanking code and REG_WRITE, routed to a test-defined recorder.
 */
#pragma once
#include <stdint.h>

#define GPIO_OUT_W1TS_REG   0x1008u
#define GPIO_OUT_W1TC_REG   0x100Cu
#define GPIO_OUT1_W1TS_REG  0x1014u
#define GPIO_OUT1_W1TC_REG  0x1018u

void mock_reg_write(uint32_t ulReg, uint32_t ulValue);
#define REG_WRITE(reg, val) mock_reg_write((reg), (val))
