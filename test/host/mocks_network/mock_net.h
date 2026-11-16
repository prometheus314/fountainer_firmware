// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * mock_net — state and controls of the network host-test mocks
 * (test/host/mocks_network). One instance per test process; every mock
 * records its calls in g_mn and takes its scripted results from there.
 * mock_net_reset() restores the defaults ("everything succeeds").
 */
#pragma once
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_https_server.h"
#include "esp_netif.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MOCK_MAX_TASKS     8
#define MOCK_MAX_WORK      32
#define MOCK_MAX_HANDLERS  4
#define MOCK_WS_SENT_MAX   16384

typedef struct {
    /* ---- tasks ------------------------------------------------------- */
    struct {
        TaskFunction_t fn; void *arg; char name[24];
        uint32_t stack; unsigned prio; int core;
    } tasks[MOCK_MAX_TASKS];
    int        task_n;
    BaseType_t task_create_ret;       /* pdPASS by default                  */
    bool       task_running;          /* inside mock_task_run()             */
    jmp_buf    task_jmp;
    int        task_delete_calls;
    uint32_t   task_delay_total;      /* sum of vTaskDelay ticks (= ms)     */
    int        restart_calls;         /* esp_restart                        */
    int        queue_idle_budget;     /* empty receives before the task ends */

    /* ---- esp_timer one-shot ------------------------------------------ */
    esp_timer_cb_t timer_cb; void *timer_arg;
    esp_err_t  timer_create_ret;
    bool       timer_armed;
    uint64_t   timer_timeout_us;
    int        timer_start_calls, timer_stop_calls;

    /* ---- event loop / event group ------------------------------------ */
    struct { esp_event_base_t base; int32_t id; esp_event_handler_t fn; void *arg; }
               handlers[MOCK_MAX_HANDLERS];
    int        handler_n;
    uint32_t   evgroup_bits;
    int        evgroup_wait_calls; uint32_t evgroup_wait_ticks;

    /* ---- Wi-Fi driver ------------------------------------------------- */
    wifi_config_t wifi_cfg_set;       /* last esp_wifi_set_config            */
    wifi_config_t wifi_cfg_stored;    /* returned by esp_wifi_get_config     */
    esp_err_t  wifi_set_config_ret, wifi_get_config_ret, wifi_start_ret;
    int        wifi_set_config_calls, wifi_start_calls, wifi_stop_calls;
    int        wifi_connect_calls, wifi_disconnect_calls;
    int        wifi_ps_calls; wifi_ps_type_t wifi_ps_last;
    wifi_country_t wifi_country; int wifi_country_calls;
    esp_err_t  wifi_ap_info_ret; int8_t wifi_rssi;

    /* ---- esp_netif ---------------------------------------------------- */
    bool       netif_create_null;
    int        dhcpc_start_calls, dhcpc_stop_calls;
    int        set_ip_calls; esp_netif_ip_info_t set_ip_last;
    int        set_dns_calls; esp_ip4_addr_t set_dns_last;

    /* ---- resolver ------------------------------------------------------ */
    int        dns_ret;               /* getaddrinfo result, default EAI_FAIL */
    bool       dns_null_res;          /* result 0 but no address list       */
    uint32_t   dns_addr;              /* network byte order                 */
    int        dns_calls, dns_free_calls;
    char       dns_last_node[128];

    /* ---- httpd / WebSocket --------------------------------------------- */
    esp_err_t  ssl_start_ret;
    int        ssl_start_calls, ssl_stop_calls;
    httpd_ssl_config_t ssl_cfg;       /* copy of the config passed to start  */
    const httpd_uri_t *uri;           /* registered URI handler             */
    /* inbound frame served by httpd_ws_recv_frame */
    httpd_ws_type_t ws_in_type; size_t ws_in_len; const uint8_t *ws_in_data;
    esp_err_t  ws_hdr_ret, ws_payload_ret;
    int        ws_payload_reads;      /* payload actually pulled off the wire */
    size_t     ws_payload_max_len;    /* max_len of the last payload read    */
    /* outbound */
    esp_err_t  ws_send_ret; int ws_send_calls; int ws_send_fd;
    char       ws_sent[MOCK_WS_SENT_MAX]; size_t ws_sent_len;
    esp_err_t  queue_work_ret;
    struct { httpd_work_fn_t fn; void *arg; } work[MOCK_MAX_WORK];
    int        work_n; int queue_work_calls;
    int        trigger_close_calls; int trigger_close_fd;

    /* ---- OTA ------------------------------------------------------------ */
    esp_err_t  ota_begin_ret; bool ota_begin_null_handle;
    int        ota_begin_calls, ota_perform_calls, ota_finish_calls, ota_abort_calls;
    int        ota_in_progress_steps; /* IN_PROGRESS results before the final */
    esp_err_t  ota_perform_final_ret; bool ota_complete;
    esp_err_t  ota_finish_ret;
    int        ota_image_size;
    esp_http_client_config_t ota_http; char ota_url[300];
    bool       part_null; esp_partition_t part;
    const uint8_t *part_data; size_t part_data_len;
    esp_err_t  part_read_ret; int part_read_calls;
} mock_net_t;

extern mock_net_t g_mn;

void mock_net_reset(void);

/* Run a recorded task body until it deletes itself, restarts the device,
 * blocks on an empty semaphore or exhausts the queue idle budget. */
void mock_task_run(int idx);
/* Deliver an event to every matching registered handler. */
void mock_event_post(esp_event_base_t base, int32_t id, void *data);
/* Fire the armed one-shot timer (no-op when not armed). */
void mock_timer_fire(void);
/* Run and drop all work items queued through httpd_queue_work. */
void mock_httpd_run_work(void);
