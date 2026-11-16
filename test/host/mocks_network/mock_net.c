// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * See mock_net.h. */
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_net.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

mock_net_t g_mn;
esp_event_base_t WIFI_EVENT = "WIFI_EVENT";
esp_event_base_t IP_EVENT   = "IP_EVENT";

void mock_net_reset(void)
{
    memset(&g_mn, 0, sizeof g_mn);
    g_mn.task_create_ret = pdPASS;
    g_mn.dns_ret = EAI_FAIL;
    g_mn.ota_complete = true;
    g_mn.part.size = 0x200000;
}

/* Leave the running mock task; outside one this is a test set-up error. */
static void task_leave(const char *why)
{
    if (!g_mn.task_running) {
        fprintf(stderr, "mock_net: %s outside a mock task\n", why);
        exit(2);
    }
    longjmp(g_mn.task_jmp, 1);
}

/* ---- tasks ------------------------------------------------------------ */
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                   void *arg, UBaseType_t prio, TaskHandle_t *out, int core)
{
    if (g_mn.task_create_ret != pdPASS || g_mn.task_n >= MOCK_MAX_TASKS) return pdFALSE;
    g_mn.tasks[g_mn.task_n].fn = fn;
    g_mn.tasks[g_mn.task_n].arg = arg;
    snprintf(g_mn.tasks[g_mn.task_n].name, sizeof g_mn.tasks[0].name, "%s", name);
    g_mn.tasks[g_mn.task_n].stack = stack;
    g_mn.tasks[g_mn.task_n].prio = prio;
    g_mn.tasks[g_mn.task_n].core = core;
    if (out) *out = (TaskHandle_t)&g_mn.tasks[g_mn.task_n];
    g_mn.task_n++;
    return pdPASS;
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out)
{
    return xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, tskNO_AFFINITY);
}
void mock_task_run(int idx)
{
    g_mn.task_running = true;
    if (!setjmp(g_mn.task_jmp)) g_mn.tasks[idx].fn(g_mn.tasks[idx].arg);
    g_mn.task_running = false;
}
void vTaskDelete(TaskHandle_t h)
{
    (void)h;
    g_mn.task_delete_calls++;
    task_leave("vTaskDelete");
}
void vTaskDelay(TickType_t ticks) { g_mn.task_delay_total += ticks; }
void esp_restart(void)
{
    g_mn.restart_calls++;
    task_leave("esp_restart");
}

/* ---- semaphores ---------------------------------------------------------- */
struct mock_sem { int count; int max; };

/* Semaphores are never deleted by the code under test: hand them out from a
 * static pool so repeated init calls of a test do not show up as leaks. */
static SemaphoreHandle_t sem_new(int max, int initial)
{
    static struct mock_sem s_astPool[64];
    static int s_slUsed;
    if (s_slUsed >= 64) return NULL;
    struct mock_sem *s = &s_astPool[s_slUsed++];
    s->max = max; s->count = initial;
    return s;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void)  { return sem_new(1, 1); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return sem_new(1, 0); }
SemaphoreHandle_t xSemaphoreCreateCounting(unsigned max, unsigned initial)
{
    return sem_new((int)max, (int)initial);
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t ticks)
{
    if (!h) return pdFALSE;
    if (h->count > 0) { h->count--; return pdTRUE; }
    if (ticks == portMAX_DELAY) {
        /* Would block forever on the target. Inside a mock task that is the
         * normal "wait for work"; anywhere else it is a deadlock. */
        if (g_mn.task_running) longjmp(g_mn.task_jmp, 1);
        fprintf(stderr, "mock_net: DEADLOCK - blocking take of an empty semaphore\n");
        exit(2);
    }
    return pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    if (!h || h->count >= h->max) return pdFALSE;
    h->count++;
    return pdTRUE;
}
int mock_sem_count(SemaphoreHandle_t h) { return h ? h->count : -1; }

/* ---- queues ---------------------------------------------------------------- */
struct mock_queue { unsigned depth, item, n; uint8_t *buf; };

QueueHandle_t xQueueCreate(unsigned depth, unsigned item_size)
{
    struct mock_queue *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->depth = depth; q->item = item_size;
    q->buf = calloc(depth, item_size);
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    (void)ticks;
    if (q->n >= q->depth) return pdFALSE;
    memcpy(q->buf + (size_t)q->n * q->item, item, q->item);
    q->n++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks)
{
    (void)ticks;
    if (q->n == 0) {
        if (g_mn.queue_idle_budget > 0) { g_mn.queue_idle_budget--; return pdFALSE; }
        if (g_mn.task_running) longjmp(g_mn.task_jmp, 1);
        return pdFALSE;
    }
    memcpy(out, q->buf, q->item);
    q->n--;
    memmove(q->buf, q->buf + q->item, (size_t)q->n * q->item);
    return pdTRUE;
}
int mock_queue_len(QueueHandle_t q) { return q ? (int)q->n : -1; }

/* ---- event groups ---------------------------------------------------------- */
struct mock_evgroup { int unused; };

EventGroupHandle_t xEventGroupCreate(void)
{
    static struct mock_evgroup s_stGroup;
    return &s_stGroup;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    (void)g; g_mn.evgroup_bits |= bits; return g_mn.evgroup_bits;
}
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{
    (void)g; g_mn.evgroup_bits &= ~bits; return g_mn.evgroup_bits;
}
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits, BaseType_t clear,
                                BaseType_t all, TickType_t ticks)
{
    (void)g; (void)all;
    g_mn.evgroup_wait_calls++; g_mn.evgroup_wait_ticks = ticks;
    EventBits_t r = g_mn.evgroup_bits;
    if (clear) g_mn.evgroup_bits &= ~bits;
    return r;
}

/* ---- esp_timer ------------------------------------------------------------- */
struct mock_esp_timer { int unused; };

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    static struct mock_esp_timer s_stTimer;
    if (g_mn.timer_create_ret != ESP_OK) return g_mn.timer_create_ret;
    g_mn.timer_cb = args->callback; g_mn.timer_arg = args->arg;
    *out = &s_stTimer;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t h, uint64_t timeout_us)
{
    (void)h;
    g_mn.timer_start_calls++; g_mn.timer_armed = true; g_mn.timer_timeout_us = timeout_us;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t h)
{
    (void)h;
    g_mn.timer_stop_calls++; g_mn.timer_armed = false;
    return ESP_OK;
}
void mock_timer_fire(void)
{
    if (!g_mn.timer_armed || !g_mn.timer_cb) return;
    g_mn.timer_armed = false;
    g_mn.timer_cb(g_mn.timer_arg);
}

/* ---- event loop ------------------------------------------------------------ */
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id,
                                              esp_event_handler_t handler, void *arg,
                                              esp_event_handler_instance_t *instance)
{
    (void)instance;
    if (g_mn.handler_n >= MOCK_MAX_HANDLERS) return ESP_FAIL;
    g_mn.handlers[g_mn.handler_n].base = base;
    g_mn.handlers[g_mn.handler_n].id = id;
    g_mn.handlers[g_mn.handler_n].fn = handler;
    g_mn.handlers[g_mn.handler_n].arg = arg;
    g_mn.handler_n++;
    return ESP_OK;
}
void mock_event_post(esp_event_base_t base, int32_t id, void *data)
{
    for (int i = 0; i < g_mn.handler_n; i++)
        if (g_mn.handlers[i].base == base &&
            (g_mn.handlers[i].id == ESP_EVENT_ANY_ID || g_mn.handlers[i].id == id))
            g_mn.handlers[i].fn(g_mn.handlers[i].arg, base, id, data);
}

/* ---- Wi-Fi ------------------------------------------------------------------ */
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { (void)mode; return ESP_OK; }
esp_err_t esp_wifi_set_country(const wifi_country_t *c)
{
    g_mn.wifi_country = *c; g_mn.wifi_country_calls++;
    return ESP_OK;
}
esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *cfg)
{
    (void)ifx;
    g_mn.wifi_set_config_calls++;
    if (g_mn.wifi_set_config_ret != ESP_OK) return g_mn.wifi_set_config_ret;
    g_mn.wifi_cfg_set = *cfg;
    return ESP_OK;
}
esp_err_t esp_wifi_get_config(wifi_interface_t ifx, wifi_config_t *cfg)
{
    (void)ifx;
    if (g_mn.wifi_get_config_ret != ESP_OK) return g_mn.wifi_get_config_ret;
    *cfg = g_mn.wifi_cfg_stored;
    return ESP_OK;
}
esp_err_t esp_wifi_start(void)      { g_mn.wifi_start_calls++; return g_mn.wifi_start_ret; }
esp_err_t esp_wifi_stop(void)       { g_mn.wifi_stop_calls++; return ESP_OK; }
esp_err_t esp_wifi_connect(void)    { g_mn.wifi_connect_calls++; return ESP_OK; }
esp_err_t esp_wifi_disconnect(void) { g_mn.wifi_disconnect_calls++; return ESP_OK; }
esp_err_t esp_wifi_set_ps(wifi_ps_type_t ps)
{
    g_mn.wifi_ps_calls++; g_mn.wifi_ps_last = ps;
    return ESP_OK;
}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    if (g_mn.wifi_ap_info_ret != ESP_OK) return g_mn.wifi_ap_info_ret;
    ap->rssi = g_mn.wifi_rssi;
    return ESP_OK;
}

/* ---- esp_netif --------------------------------------------------------------- */
struct mock_esp_netif { int unused; };

esp_err_t esp_netif_str_to_ip4(const char *src, esp_ip4_addr_t *dst)
{
    struct in_addr stAddr;
    if (!src || !dst || inet_pton(AF_INET, src, &stAddr) != 1) return ESP_FAIL;
    dst->addr = stAddr.s_addr;
    return ESP_OK;
}
esp_err_t esp_netif_init(void) { return ESP_OK; }
esp_netif_t *esp_netif_create_default_wifi_sta(void)
{
    static struct mock_esp_netif s_stNetif;
    return g_mn.netif_create_null ? NULL : &s_stNetif;
}
esp_err_t esp_netif_dhcpc_start(esp_netif_t *n) { (void)n; g_mn.dhcpc_start_calls++; return ESP_OK; }
esp_err_t esp_netif_dhcpc_stop(esp_netif_t *n)  { (void)n; g_mn.dhcpc_stop_calls++; return ESP_OK; }
esp_err_t esp_netif_set_ip_info(esp_netif_t *n, const esp_netif_ip_info_t *info)
{
    (void)n; g_mn.set_ip_calls++; g_mn.set_ip_last = *info;
    return ESP_OK;
}
esp_err_t esp_netif_set_dns_info(esp_netif_t *n, esp_netif_dns_type_t t,
                                 esp_netif_dns_info_t *dns)
{
    (void)n; (void)t; g_mn.set_dns_calls++; g_mn.set_dns_last = dns->ip.u_addr.ip4;
    return ESP_OK;
}

/* ---- resolver ---------------------------------------------------------------- */
int mock_getaddrinfo(const char *node, const char *service,
                     const struct addrinfo *hints, struct addrinfo **res)
{
    (void)service; (void)hints;
    g_mn.dns_calls++;
    snprintf(g_mn.dns_last_node, sizeof g_mn.dns_last_node, "%s", node ? node : "");
    *res = NULL;
    if (g_mn.dns_ret != 0 || g_mn.dns_null_res) return g_mn.dns_ret;
    struct addrinfo *ai = calloc(1, sizeof *ai);
    struct sockaddr_in *sa = calloc(1, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_addr.s_addr = g_mn.dns_addr;
    ai->ai_family = AF_INET;
    ai->ai_addr = (struct sockaddr *)sa;
    ai->ai_addrlen = sizeof *sa;
    *res = ai;
    return 0;
}
void mock_freeaddrinfo(struct addrinfo *res)
{
    g_mn.dns_free_calls++;
    if (res) { free(res->ai_addr); free(res); }
}

/* ---- httpd / WebSocket --------------------------------------------------------- */
esp_err_t httpd_ssl_start(httpd_handle_t *handle, httpd_ssl_config_t *config)
{
    static int s_slServer;
    g_mn.ssl_start_calls++;
    g_mn.ssl_cfg = *config;
    if (g_mn.ssl_start_ret != ESP_OK) return g_mn.ssl_start_ret;
    *handle = &s_slServer;
    return ESP_OK;
}
esp_err_t httpd_ssl_stop(httpd_handle_t handle) { (void)handle; g_mn.ssl_stop_calls++; return ESP_OK; }
esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri)
{
    (void)handle; g_mn.uri = uri;
    return ESP_OK;
}
esp_err_t httpd_ws_recv_frame(httpd_req_t *req, httpd_ws_frame_t *pkt, size_t max_len)
{
    (void)req;
    if (max_len == 0) {                       /* header only: length + type */
        if (g_mn.ws_hdr_ret != ESP_OK) return g_mn.ws_hdr_ret;
        pkt->len = g_mn.ws_in_len;
        pkt->type = g_mn.ws_in_type;
        return ESP_OK;
    }
    if (pkt->len > max_len) return ESP_ERR_INVALID_SIZE;
    if (g_mn.ws_payload_ret != ESP_OK) return g_mn.ws_payload_ret;
    if (pkt->len && g_mn.ws_in_data) memcpy(pkt->payload, g_mn.ws_in_data, pkt->len);
    g_mn.ws_payload_reads++;
    g_mn.ws_payload_max_len = max_len;
    return ESP_OK;
}
esp_err_t httpd_ws_send_frame_async(httpd_handle_t hd, int fd, httpd_ws_frame_t *frame)
{
    (void)hd;
    g_mn.ws_send_calls++; g_mn.ws_send_fd = fd;
    g_mn.ws_sent_len = frame->len < MOCK_WS_SENT_MAX - 1 ? frame->len : MOCK_WS_SENT_MAX - 1;
    memcpy(g_mn.ws_sent, frame->payload, g_mn.ws_sent_len);
    g_mn.ws_sent[g_mn.ws_sent_len] = '\0';
    return g_mn.ws_send_ret;
}
esp_err_t httpd_queue_work(httpd_handle_t handle, httpd_work_fn_t work, void *arg)
{
    (void)handle;
    g_mn.queue_work_calls++;
    if (g_mn.queue_work_ret != ESP_OK || g_mn.work_n >= MOCK_MAX_WORK)
        return g_mn.queue_work_ret != ESP_OK ? g_mn.queue_work_ret : ESP_FAIL;
    g_mn.work[g_mn.work_n].fn = work; g_mn.work[g_mn.work_n].arg = arg;
    g_mn.work_n++;
    return ESP_OK;
}
void mock_httpd_run_work(void)
{
    for (int i = 0; i < g_mn.work_n; i++) g_mn.work[i].fn(g_mn.work[i].arg);
    g_mn.work_n = 0;
}
esp_err_t httpd_sess_trigger_close(httpd_handle_t handle, int sockfd)
{
    (void)handle;
    g_mn.trigger_close_calls++; g_mn.trigger_close_fd = sockfd;
    return ESP_OK;
}
int httpd_req_to_sockfd(httpd_req_t *r) { return r->mock_sockfd; }

/* ---- OTA ------------------------------------------------------------------------ */
esp_err_t esp_https_ota_begin(const esp_https_ota_config_t *cfg, esp_https_ota_handle_t *h)
{
    static int s_slHandle;
    g_mn.ota_begin_calls++;
    g_mn.ota_http = *cfg->http_config;
    snprintf(g_mn.ota_url, sizeof g_mn.ota_url, "%s", cfg->http_config->url);
    *h = g_mn.ota_begin_null_handle ? NULL : &s_slHandle;
    return g_mn.ota_begin_ret;
}
esp_err_t esp_https_ota_perform(esp_https_ota_handle_t h)
{
    (void)h;
    g_mn.ota_perform_calls++;
    if (g_mn.ota_in_progress_steps > 0) {
        g_mn.ota_in_progress_steps--;
        return ESP_ERR_HTTPS_OTA_IN_PROGRESS;
    }
    return g_mn.ota_perform_final_ret;
}
esp_err_t esp_https_ota_finish(esp_https_ota_handle_t h)
{
    (void)h; g_mn.ota_finish_calls++;
    return g_mn.ota_finish_ret;
}
esp_err_t esp_https_ota_abort(esp_https_ota_handle_t h) { (void)h; g_mn.ota_abort_calls++; return ESP_OK; }
int  esp_https_ota_get_image_size(esp_https_ota_handle_t h) { (void)h; return g_mn.ota_image_size; }
int  esp_https_ota_get_image_len_read(esp_https_ota_handle_t h)
{
    (void)h;
    return g_mn.ota_in_progress_steps > 0 ? g_mn.ota_image_size / 2 : g_mn.ota_image_size;
}
bool esp_https_ota_is_complete_data_received(esp_https_ota_handle_t h) { (void)h; return g_mn.ota_complete; }

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start)
{
    (void)start;
    return g_mn.part_null ? NULL : &g_mn.part;
}
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    (void)p;
    g_mn.part_read_calls++;
    if (g_mn.part_read_ret != ESP_OK) return g_mn.part_read_ret;
    memset(dst, 0xFF, n);                     /* erased flash beyond the image */
    if (off < g_mn.part_data_len) {
        size_t m = g_mn.part_data_len - off;
        memcpy(dst, g_mn.part_data + off, m < n ? m : n);
    }
    return ESP_OK;
}
