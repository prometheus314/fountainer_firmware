// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: TWAI (CAN) driver as used by canopen_task.c. Defined by the
 * test: a scripted receive queue, a transmit recorder, alerts and status.
 */
#pragma once
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "driver/gpio.h"

typedef enum { TWAI_MODE_NORMAL = 0, TWAI_MODE_NO_ACK, TWAI_MODE_LISTEN_ONLY } twai_mode_t;

typedef struct {
    twai_mode_t mode;
    gpio_num_t  tx_io;
    gpio_num_t  rx_io;
    uint32_t    tx_queue_len;
    uint32_t    rx_queue_len;
    uint32_t    alerts_enabled;
} twai_general_config_t;
#define TWAI_GENERAL_CONFIG_DEFAULT(tx, rx, m) { .mode = (m), .tx_io = (tx), .rx_io = (rx) }

typedef struct { uint32_t kbps; } twai_timing_config_t;
#define TWAI_TIMING_CONFIG_10KBITS()   { 10 }
#define TWAI_TIMING_CONFIG_20KBITS()   { 20 }
#define TWAI_TIMING_CONFIG_50KBITS()   { 50 }
#define TWAI_TIMING_CONFIG_100KBITS()  { 100 }
#define TWAI_TIMING_CONFIG_125KBITS()  { 125 }
#define TWAI_TIMING_CONFIG_250KBITS()  { 250 }
#define TWAI_TIMING_CONFIG_500KBITS()  { 500 }
#define TWAI_TIMING_CONFIG_800KBITS()  { 800 }
#define TWAI_TIMING_CONFIG_1MBITS()    { 1000 }

typedef struct { uint32_t acceptance_code; uint32_t acceptance_mask; } twai_filter_config_t;
#define TWAI_FILTER_CONFIG_ACCEPT_ALL() { 0, 0xFFFFFFFFu }

#define TWAI_ALERT_BUS_RECOVERED  0x0001u
#define TWAI_ALERT_ERR_ACTIVE     0x0002u
#define TWAI_ALERT_ERR_PASS       0x0004u
#define TWAI_ALERT_BUS_OFF        0x0008u
#define TWAI_ALERT_RX_QUEUE_FULL  0x0010u

typedef struct {
    uint32_t extd : 1;
    uint32_t rtr  : 1;
    uint32_t identifier;
    uint8_t  data_length_code;
    uint8_t  data[8];
} twai_message_t;

typedef struct {
    uint32_t tx_failed_count;
    uint32_t bus_error_count;
} twai_status_info_t;

esp_err_t twai_driver_install(const twai_general_config_t *pstG, const twai_timing_config_t *pstT,
                              const twai_filter_config_t *pstF);
esp_err_t twai_driver_uninstall(void);
esp_err_t twai_start(void);
esp_err_t twai_stop(void);
esp_err_t twai_transmit(const twai_message_t *pstMsg, TickType_t xTicks);
esp_err_t twai_receive(twai_message_t *pstMsg, TickType_t xTicks);
esp_err_t twai_read_alerts(uint32_t *pulAlerts, TickType_t xTicks);
esp_err_t twai_initiate_recovery(void);
esp_err_t twai_get_status_info(twai_status_info_t *pstOut);
