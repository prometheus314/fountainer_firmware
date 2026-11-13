// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: the shared esp_err.h plus the error codes the device layer uses.
 */
#pragma once
#include "../mocks/esp_err.h"

#ifndef ESP_ERR_NO_MEM
#define ESP_ERR_NO_MEM         0x101
#endif
#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE  0x103
#endif
#ifndef ESP_ERR_NOT_FOUND
#define ESP_ERR_NOT_FOUND      0x105
#endif
#ifndef ESP_ERR_TIMEOUT
#define ESP_ERR_TIMEOUT        0x107
#endif
