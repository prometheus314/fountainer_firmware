// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock: minimale FreeRTOS-Typen fuer datapoints.c (kein RTOS). */
#pragma once
#include <stdint.h>
#include <assert.h>

typedef uint32_t TickType_t;
typedef int      BaseType_t;

#define portMAX_DELAY   0xffffffffUL
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE          1
#define pdFALSE         0

#define configASSERT(x) assert(x)
