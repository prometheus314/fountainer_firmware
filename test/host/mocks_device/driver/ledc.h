// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: LEDC PWM as used by hal.c for the solid-state relay (timer +
 * channel config, duty set/update). Defined by the test.
 */
#pragma once
#include <stdint.h>
#include "esp_err.h"

#define LEDC_TIMER_0          0
#define LEDC_LOW_SPEED_MODE   0
#define LEDC_CHANNEL_0        0
#define LEDC_TIMER_10_BIT     10
#define LEDC_AUTO_CLK         0
#define LEDC_INTR_DISABLE     0

typedef struct {
    int      speed_mode;
    int      duty_resolution;
    int      timer_num;
    uint32_t freq_hz;
    int      clk_cfg;
} ledc_timer_config_t;

typedef struct {
    int      speed_mode;
    int      channel;
    int      timer_sel;
    int      intr_type;
    int      gpio_num;
    uint32_t duty;
    int      hpoint;
} ledc_channel_config_t;

esp_err_t ledc_timer_config(const ledc_timer_config_t *pstCfg);
esp_err_t ledc_channel_config(const ledc_channel_config_t *pstCfg);
esp_err_t ledc_set_duty(int iMode, int iChannel, uint32_t ulDuty);
esp_err_t ledc_update_duty(int iMode, int iChannel);
