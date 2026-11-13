// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/* Host mock: on-chip temperature sensor (defined by the test). */
#pragma once
#include "esp_err.h"

typedef struct mock_tsens *temperature_sensor_handle_t;
typedef struct { int range_min; int range_max; } temperature_sensor_config_t;
#define TEMPERATURE_SENSOR_CONFIG_DEFAULT(min, max) { (min), (max) }

esp_err_t temperature_sensor_install(const temperature_sensor_config_t *pstCfg,
                                     temperature_sensor_handle_t *phOut);
esp_err_t temperature_sensor_enable(temperature_sensor_handle_t h);
esp_err_t temperature_sensor_get_celsius(temperature_sensor_handle_t h, float *pflOut);
