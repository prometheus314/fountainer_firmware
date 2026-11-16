// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: extends the shared esp_err.h mock with the error codes the
 * network layer uses. */
#pragma once
#include "../mocks/esp_err.h"

#ifndef ESP_ERR_NO_MEM
#define ESP_ERR_NO_MEM        0x101
#endif
#ifndef ESP_ERR_INVALID_SIZE
#define ESP_ERR_INVALID_SIZE  0x104
#endif
#ifndef ESP_ERR_NOT_FOUND
#define ESP_ERR_NOT_FOUND     0x105
#endif
#ifndef ESP_ERR_INVALID_CRC
#define ESP_ERR_INVALID_CRC   0x109
#endif
