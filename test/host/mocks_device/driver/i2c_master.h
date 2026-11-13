// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: new I2C master driver API as used by hal.c (bus, one device,
 * probe, transmit, transmit+receive). Defined by the test (simulated ADC).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/gpio.h"

#define I2C_NUM_0             0
#define I2C_CLK_SRC_DEFAULT   0
#define I2C_ADDR_BIT_LEN_7    0

typedef struct mock_i2c_bus *i2c_master_bus_handle_t;
typedef struct mock_i2c_dev *i2c_master_dev_handle_t;

typedef struct {
    int        i2c_port;
    gpio_num_t sda_io_num;
    gpio_num_t scl_io_num;
    int        clk_source;
    uint8_t    glitch_ignore_cnt;
    struct { uint32_t enable_internal_pullup : 1; } flags;
} i2c_master_bus_config_t;

typedef struct {
    int      dev_addr_length;
    uint16_t device_address;
    uint32_t scl_speed_hz;
} i2c_device_config_t;

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *pstCfg, i2c_master_bus_handle_t *phBus);
esp_err_t i2c_master_probe(i2c_master_bus_handle_t hBus, uint16_t usAddr, int iTimeoutMs);
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t hBus, const i2c_device_config_t *pstCfg,
                                    i2c_master_dev_handle_t *phDev);
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t hDev, const uint8_t *pucData, size_t szLen,
                              int iTimeoutMs);
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t hDev, const uint8_t *pucTx,
                                      size_t szTx, uint8_t *pucRx, size_t szRx, int iTimeoutMs);
