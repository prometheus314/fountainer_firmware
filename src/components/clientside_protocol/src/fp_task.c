// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* fp_task — FreeRTOS communication task: wires up fp_ws + fp_session and
 * drives periodic heartbeat/dp_report. ESP-IDF-specific. Implements every
 * fountain_proto_* function (fountain_proto.h) plus fp_now_ms() and owns the
 * tasks "fp_task" (1-s scheduler) and "fp_tx" (serialized sender). */
#include "fountain_proto.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "fp_envelope.h"
#include "fp_session.h"
#include "fp_ws.h"
#include "fountain_msgs.h"

/* fp_task.c — FreeRTOS binding of the protocol client (the fountain_proto_* API).
 *
 * Glues fp_ws (transport) and fp_session (state machine) together and owns the two
 * component tasks:
 *   fp_task  (task_fn, prio 5, 8 KB): 1-s tick — heartbeat/dp_report/on-change
 *            grid, on_session_lost edge, WD_SESSION progress via cfg->on_alive
 *   fp_tx    (tx_task_fn, prio 5, 4 KB): the ONLY task that calls fp_ws_send;
 *            every sender enqueues malloc'd frames into s_ctx.txq
 * A third context is the IDF websocket task, which calls on_ws (connect/data/
 * disconnect) and thereby runs fp_session_message_handle and all application
 * callbacks (task_com.c) — under s_ctx.lock.
 * Single instance (s_ctx); started once by task_com.c (com_starter_task) after the
 * first WLAN connect. Counterpart for the local maintenance server: local_server.c.
 */
static const char *TAG = "fp_task";

#define FP_TXQ_DEPTH 8   /* outgoing frames in flight (see tx_task) */

/* The one protocol-client instance. */
typedef struct {
    const fp_config_t *cfg;      /* task_com.c s_stCfg (long-lived, referenced)  */
    fp_ws_t           *ws;       /* transport wrapper (fp_ws.c)                   */
    fp_session_t       session;  /* protocol state machine (fp_session.c)         */
    SemaphoreHandle_t  lock;     /* serialises session access: on_ws vs task_fn vs
                                  * fountain_proto_ota_failed_note (NOT recursive) */
    TaskHandle_t       task;     /* fp_task (task_fn)                              */
    QueueHandle_t      txq;      /* char* items (malloc'd JSON frames) */
    TaskHandle_t       tx_task;  /* fp_tx (tx_task_fn)                             */
} fp_ctx_t;

static fp_ctx_t s_ctx;

/* Slow mode (power saving): stretch heartbeat AND dp_report to the same 60 s
 * grid -> the WiFi modem only has to wake for one TX window per minute.
 * The server's offline watchdog must be >= 150 s for this (see
 * FOUNTAIN_HEARTBEAT_TIMEOUT_MS on the server side). */
#define FP_SLOW_INTERVAL_S 60
/* Slow-grid switch; written from main (comm_adaptation_apply), read by task_fn. */
static volatile bool s_slow_mode = false;

/* fountain_proto_slow_mode_set — switch heartbeat + dp_report to the 60-s grid.
 *
 * Lock-free flag; takes effect on the next 1-s tick of task_fn. On-change reports
 * (fill_changes) keep running every second regardless of the mode.
 * Called by: comm_adaptation_apply (main.c) = power LOW OR link POOR
 * Related: FP_SLOW_INTERVAL_S, power_mgmt proto_slow provider, EVT_LINK_STATE_CHANGED
 */
void fountain_proto_slow_mode_set(bool slow) { s_slow_mode = slow; }

/* fountain_proto_running — true while the cloud session is negotiated and running.
 *
 * Unlocked read of session.running (a bool, atomic on Xtensa). "Running" is a STATE,
 * not progress — a half-open wedge keeps it true (see s_tx_ok_count below).
 * Called by: power_mgmt session_up provider (main.c wire_core_hooks)
 * Related: fp_session_running, cfg->on_alive (the actual progress signal)
 */
bool fountain_proto_running(void) { return fp_session_running(&s_ctx.session); }

/* fountain_proto_recover — stage-1 watchdog action: hard WS-client restart.
 *
 * Stage-1 recovery action for the app_watchdog's WD_SESSION channel:
 * hard-restart the WS client (tears down + recreates the connection).
 * Returns false before fountain_proto_start ran. Blocks the calling app_wd task
 * until the IDF client task has stopped (fp_ws_restart joins it). Does not take
 * s_ctx.lock — the session is reset by the resulting DISCONNECTED/CONNECTED events.
 * Called by: wd_glue_session_recover (main/watchdog_table.c), from the app_wd task
 * Calls: fp_ws_restart
 * Related: WD_CH_SESSION (180 s deadline, 5 soft restarts, then reboot if link up)
 */
bool fountain_proto_recover(void)
{
    if (!s_ctx.ws) return false;
    fp_ws_restart(s_ctx.ws);
    return true;
}

/* fp_now_ms — wall-clock timestamp for the message envelope "ts" field.
 *
 * Unix ms once the time (SNTP) is set; otherwise 0 (spec allows ts=0). Based on
 * time(NULL), so the resolution is 1 s (ts is always a multiple of 1000). The
 * threshold 1600000000 (Sept 2020) distinguishes "epoch not set" from real time.
 * Host tests provide their own fixed stub (test_session.c).
 * Called by: fp_session.c / fp_task.c via fp_envelope_build args, local_protocol.c
 * Related: esp_netif_sntp_init in main.c (pool.ntp.org), ts also enters the MAC
 */
int64_t fp_now_ms(void) {
    time_t t = time(NULL);
    if (t < 1600000000) return 0;        /* not yet synchronized */
    return (int64_t)t * 1000;
}

/* uptime_s — seconds since boot (esp_timer), the time base of task_fn's grids.
 *
 * Called by: task_fn (heartbeat/report scheduling and the heartbeat uptime field)
 */
static uint32_t uptime_s(void) {
    return (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

/* ---- Serialized TX path -------------------------------------------------
 * NEVER send on the WebSocket from the WS client's OWN task: the DATA event
 * callback (on_ws -> fp_session_message_handle -> reply) runs inside that
 * task, and a large reply (e.g. a full dp_read snapshot > buffer_size) then
 * blocks in esp_websocket_client_send_text() while the client task is stuck
 * dispatching the event -> self-deadlock. All senders therefore enqueue the
 * frame here; the dedicated tx_task ships it from its own context. */

/* tx_enqueue_owned — hand a malloc'd frame to the serialized TX queue.
 *
 * Takes ownership of the malloc'd frame; frees it if the queue is full. Waits up to
 * 1 s for a free slot (FP_TXQ_DEPTH = 8), then drops with a warning (NOT counted in
 * s_tx_fail_count — only send failures are). NULL json -> false. Safe from any task;
 * callers inside on_ws hold s_ctx.lock meanwhile, which is fine because the consumer
 * (tx_task_fn) never takes that lock.
 * Called by: ws_send_adapter, send_unsolicited (device_alert / ota_status)
 * Related: tx_task_fn (consumer), fp_ctx_t.txq
 */
static bool tx_enqueue_owned(fp_ctx_t *c, char *json) {
    if (!json) return false;
    if (!c->txq || xQueueSend(c->txq, &json, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "tx queue full — frame dropped");
        free(json);
        return false;
    }
    return true;
}

/* Successful transmissions since start. This is the PROGRESS anchor for the
 * watchdog heartbeat: found live 2026-07-09 — after abrupt server closes the
 * esp_websocket_client can wedge half-open WITHOUT a DISCONNECTED event, so
 * fp_session_running() stays true. A heartbeat tied to that STATE keeps the
 * WD_SESSION channel fed forever and the whole escalation goes blind; tying
 * it to actual send SUCCESS (below) starves the heartbeat in exactly that
 * case, so the watchdog restarts the client (which heals the wedge). */
static volatile uint32_t s_tx_ok_count;
static volatile uint32_t s_tx_fail_count;   /* dropped frames (link metric) */

/* fountain_proto_tx_stats — read the send counters since boot (both optional).
 *
 * Called by: link_quality_tick (network/link_quality.c) — feeds tx_fails_5m of
 *            the link score and DP Net_Send_Fail_Count
 * Related: tx_task_fn (increments), task_fn (uses ok-count as progress proof)
 */
void fountain_proto_tx_stats(uint32_t *ok, uint32_t *fail)
{
    if (ok)   *ok   = s_tx_ok_count;
    if (fail) *fail = s_tx_fail_count;
}

/* tx_task_fn — the fp_tx task: sole consumer of the TX queue.
 *
 * Blocks on txq, ships each frame through fp_ws_send (up to 10 s), bumps
 * s_tx_ok_count / s_tx_fail_count and frees the frame. Runs outside the IDF client
 * task, which is the whole point (self-deadlock guard, see the block comment above).
 * Never takes s_ctx.lock.
 * Called by: FreeRTOS (created in fountain_proto_start, prio 5, 4 KB stack)
 * Calls: fp_ws_send
 * Related: tx_enqueue_owned (producers), fountain_proto_tx_stats
 */
static void tx_task_fn(void *arg) {
    fp_ctx_t *c = (fp_ctx_t *)arg;
    char *json;
    for (;;) {
        if (xQueueReceive(c->txq, &json, portMAX_DELAY) != pdTRUE) continue;
        if (fp_ws_send(c->ws, json)) {
            s_tx_ok_count++;
        } else {
            s_tx_fail_count++;
            ESP_LOGW(TAG, "ws send failed (disconnected?) — frame dropped");
        }
        free(json);
    }
}

/* Transport adapter for fp_session: copy the frame (the session frees its
 * buffer right after this returns) and hand it to the TX queue of the
 * fp_ctx_t given as transport context — the adapter itself is instance-
 * agnostic (prerequisite for additional transports, firmware_server.md §16). */
/* ws_send_adapter — fp_transport_send_t implementation for the cloud session.
 *
 * ctx is the fp_ctx_t passed to fp_session_init (&s_ctx). strdup may return NULL on
 * OOM, which tx_enqueue_owned reports as false.
 * Called by: fp_session.c send_msg (hello, replies, heartbeat, reports)
 * Calls: tx_enqueue_owned
 * Related: local_protocol.c local_send_adapter (the local server's counterpart)
 */
static bool ws_send_adapter(void *ctx, const char *json) {
    return tx_enqueue_owned((fp_ctx_t *)ctx, strdup(json));
}

/* lock / unlock — take/give s_ctx.lock (RECURSIVE mutex).
 *
 * Held by on_ws for the whole message dispatch (incl. application callbacks),
 * by task_fn around the periodic senders and by fountain_proto_ota_failed_note.
 * The mutex is recursive ON PURPOSE: ota_start() (app callback on_ota, which
 * runs INSIDE on_ws) legitimately calls fountain_proto_ota_failed_note() when
 * it refuses an OTA (link POOR, missing url, OOM, task creation failure). With
 * a plain mutex that was a self-deadlock of the IDF websocket task (found
 * 2026-11-04): the task blocked forever, fp_task followed on the same mutex,
 * and the WD_SESSION recovery (fp_ws_restart -> esp_websocket_client_stop
 * joins the dead task) hung the app_wd task until the TWDT panicked. The same
 * owner task may now re-enter; other tasks are still mutually excluded.
 * Called by: on_ws, task_fn, fountain_proto_ota_failed_note
 */
static void lock(void)   { xSemaphoreTakeRecursive(s_ctx.lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGiveRecursive(s_ctx.lock); }

/* start_rollback — undo a partially completed fountain_proto_start().
 *
 * task_com retries the start on the next WLAN_CONNECTED edge (s_bStarted stays
 * false), so everything created so far must be released; otherwise every retry
 * leaked a mutex, a websocket client (incl. its event registration), a queue
 * and a task. Order: tasks first (they reference ws/txq), then ws, queue, mutex.
 * Called by: fountain_proto_start (failure paths only)
 * Calls: vTaskDelete, fp_ws_destroy, vQueueDelete, vSemaphoreDelete
 */
static void start_rollback(void)
{
    if (s_ctx.task)    { vTaskDelete(s_ctx.task);    s_ctx.task = NULL; }
    if (s_ctx.tx_task) { vTaskDelete(s_ctx.tx_task); s_ctx.tx_task = NULL; }
    if (s_ctx.ws)      { fp_ws_destroy(s_ctx.ws);    s_ctx.ws = NULL; }
    if (s_ctx.txq) {
        char *json;
        while (xQueueReceive(s_ctx.txq, &json, 0) == pdTRUE) free(json);
        vQueueDelete(s_ctx.txq);
        s_ctx.txq = NULL;
    }
    if (s_ctx.lock)    { vSemaphoreDelete(s_ctx.lock); s_ctx.lock = NULL; }
}

/* on_ws — transport event sink: drives the session from the IDF websocket task.
 *
 * CONNECTED: reset the session and send hello. DATA: parse/dispatch the frame
 * (fp_session_message_handle -> handlers -> task_com.c callbacks: snapshot, command,
 * dp_write, OTA start, log/history pulls). DISCONNECTED: reset the session (running
 * -> false; task_fn then reports on_session_lost). Everything under s_ctx.lock, so
 * the periodic senders in task_fn never interleave with a reply. `len` is unused
 * (data is NUL-terminated by fp_ws).
 * Called by: ws_event (fp_ws.c), IDF websocket client task
 * Calls: lock/unlock, fp_session_reset, fp_session_hello_send, fp_session_message_handle
 * Related: fountain_proto_start registers this via fp_ws_create(cfg, on_ws, &s_ctx)
 */
static void on_ws(fp_ws_event_t ev, const char *data, size_t len, void *user) {
    fp_ctx_t *c = (fp_ctx_t *)user;
    (void)len;
    lock();
    switch (ev) {
        case FP_WS_CONNECTED:
            fp_session_reset(&c->session);
            fp_session_hello_send(&c->session);
            break;
        case FP_WS_DATA:
            fp_session_message_handle(&c->session, data);
            break;
        case FP_WS_DISCONNECTED:
            fp_session_reset(&c->session);
            break;
    }
    unlock();
}

/* Connectivity supervision moved OUT of this task (work package 4): the
 * former two-stage watchdog (180 s -> WS restart, 5 fruitless restarts +
 * link -> reboot) now lives in the app_watchdog's WD_SESSION channel with
 * identical semantics. This task only REPORTS progress via cfg->on_alive
 * (once per second while the session is negotiated & running) and offers
 * fountain_proto_recover() as the stage-1 action (hard WS-client restart —
 * the esp_websocket_client was observed to wedge after aborted TLS). */
/* task_fn — the fp_task task: 1-s scheduler for periodic traffic + liveness.
 *
 * Every second: (1) if the session is not running, fire cfg->on_session_lost once on
 * the running->not-running edge and idle; (2) if a frame left the device since the
 * last tick (s_tx_ok_count changed) call cfg->on_alive (task_com -> main ->
 * wd_heartbeat(WD_CH_SESSION)); (3) under s_ctx.lock send the heartbeat when
 * hb_s elapsed, the full dp_report when rep_s elapsed, otherwise the on-change
 * report. Intervals come from cfg (30 s / 10 s) or FP_SLOW_INTERVAL_S in slow mode.
 * last_hb/last_rep start at 0, so the first heartbeat/report go out on the first
 * running tick. Note: uptime wraps after ~136 years — irrelevant in practice.
 * Called by: FreeRTOS (created in fountain_proto_start, prio 5, 8 KB stack)
 * Calls: fp_session_heartbeat_send, fp_session_dp_report_send,
 *        fp_session_dp_changes_send, fp_config_t.on_alive / on_session_lost
 * Related: fountain_proto_slow_mode_set, WD_CH_SESSION (main/watchdog_table.c)
 */
static void task_fn(void *arg) {
    fp_ctx_t *c = (fp_ctx_t *)arg;
    uint32_t last_hb = 0, last_rep = 0;
    uint32_t last_tx_ok = 0;
    bool was_running = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        uint32_t up = uptime_s();

        if (!fp_session_running(&c->session)) {
            if (was_running && c->cfg->on_session_lost)
                c->cfg->on_session_lost(c->cfg->user);
            was_running = false;
            continue;
        }
        was_running = true;

        /* Progress = a frame actually LEFT the device since the last tick
         * (heartbeat/report guarantee one send per 60-s grid, well inside
         * the 180-s deadline). Session "running" alone is NOT progress —
         * see s_tx_ok_count above (half-open wedge). */
        uint32_t tx_ok = s_tx_ok_count;
        if (tx_ok != last_tx_ok) {
            last_tx_ok = tx_ok;
            if (c->cfg->on_alive) c->cfg->on_alive(c->cfg->user);
        }
        uint32_t hb_s  = s_slow_mode ? FP_SLOW_INTERVAL_S : c->cfg->heartbeat_s;
        uint32_t rep_s = s_slow_mode ? FP_SLOW_INTERVAL_S : c->cfg->report_s;
        lock();
        if (up - last_hb >= hb_s) {
            last_hb = up;
            fp_session_heartbeat_send(&c->session, up);
        }
        if (up - last_rep >= rep_s) {
            last_rep = up;
            fp_session_dp_report_send(&c->session, NULL);
        } else {
            /* Between full reports: push ONLY changed points (discrete /
             * past-deadband) so state flips reach the server within ~1 s.
             * No-op (nothing sent) while values are steady. */
            fp_session_dp_changes_send(&c->session);
        }
        unlock();
    }
}

/* fountain_proto_start — bring up the protocol client (once per boot).
 *
 * Validates the config (auth key mandatory), creates the mutex, binds the session
 * to ws_send_adapter/&s_ctx, creates the WS wrapper, then the TX queue + fp_tx task,
 * starts the WS client (first hello goes through the queue) and finally the fp_task
 * scheduler. cfg is referenced for the process lifetime (task_com.c s_stCfg).
 * Partial failures return false WITHOUT cleaning up already created objects (the
 * caller, com_starter_task, logs and never retries — the device keeps running
 * without cloud session until the next reboot).
 * Called by: com_starter_task (network/task_com.c) after the first WLAN_CONNECTED
 * Calls: fp_session_init, fp_ws_create, xQueueCreate, xTaskCreate, fp_ws_start
 * Related: local_server_init (the local maintenance transport is independent)
 */
bool fountain_proto_start(const fp_config_t *cfg) {
    if (!cfg || !cfg->auth_key || cfg->auth_key_len == 0) {
        ESP_LOGE(TAG, "invalid configuration");
        return false;
    }
    s_ctx.cfg = cfg;
    s_ctx.lock = xSemaphoreCreateRecursiveMutex();   /* see lock() */
    if (!s_ctx.lock) return false;

    /* Transport context = this fp_ctx_t: the adapter enqueues into ITS
     * txq (instance-bound, not the file-global — firmware_server.md §16). */
    fp_session_init(&s_ctx.session, cfg, ws_send_adapter, &s_ctx);
    s_ctx.ws = fp_ws_create(cfg, on_ws, &s_ctx);
    if (!s_ctx.ws) { ESP_LOGE(TAG, "fp_ws_create failed"); start_rollback(); return false; }

    /* Serialized TX path (queue + own sender task) BEFORE the WS starts,
     * so the very first hello already goes through it. */
    s_ctx.txq = xQueueCreate(FP_TXQ_DEPTH, sizeof(char *));
    if (!s_ctx.txq) { start_rollback(); return false; }
    if (xTaskCreate(tx_task_fn, "fp_tx", 4096, &s_ctx, 5, &s_ctx.tx_task) != pdPASS) {
        ESP_LOGE(TAG, "tx task creation failed");
        start_rollback();
        return false;
    }

    if (!fp_ws_start(s_ctx.ws)) {
        ESP_LOGE(TAG, "fp_ws_start failed");
        start_rollback();
        return false;
    }
    if (xTaskCreate(task_fn, "fp_task", 8192, &s_ctx, 5, &s_ctx.task) != pdPASS) {
        ESP_LOGE(TAG, "task creation failed");
        start_rollback();
        return false;
    }
    ESP_LOGI(TAG, "started (device=%s)", cfg->device_id);
    return true;
}

/* send_unsolicited — wrap a built body into an envelope and enqueue it.
 *
 * Lock-free producer tail shared by device_alert and ota_status: envelope
 * (no in_reply_to), serialise, hand the malloc'd text to the TX queue.
 * Called by: fountain_proto_alert_send, fountain_proto_ota_status_send
 * Calls: fp_envelope_build, tx_enqueue_owned
 */
static bool send_unsolicited(fp_msg_type_t type, cJSON *body) {
    cJSON *msg = fp_envelope_build(type, body, s_ctx.cfg->serial,
                                   NULL, NULL, fp_now_ms());
    char *json = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    return tx_enqueue_owned(&s_ctx, json); /* queue owns/frees the frame */
}

/* fountain_proto_alert_send — enqueue an unsolicited device_alert (auth=none).
 *
 * Builds the alert body (datapoint/value/threshold only when datapoint != NULL,
 * detail optional), wraps it and enqueues it WITHOUT taking s_ctx.lock (pure
 * producer) — callable from the pump task, link_quality (monitor task) etc. Returns
 * false before start, on cJSON/OOM failure, or when the TX queue is full. Not gated
 * on the session state: before/without a running session the frame is dropped by
 * fp_ws_send (counted as tx_fail).
 * Called by: pump_task.c (dry_run/fault/over_pressure alerts), link_quality.c
 *            (link_poor), via the fountain_proto.h API
 * Calls: fp_device_alert_build, send_unsolicited
 */
bool fountain_proto_alert_send(const char *code, const char *severity,
                               const char *datapoint, double value,
                               double threshold, const char *detail) {
    if (!s_ctx.ws) return false;
    fp_device_alert_t a = {0};
    a.code = code; a.has_code = true;
    a.severity = severity; a.has_severity = true;
    if (datapoint) { a.datapoint = datapoint; a.has_datapoint = true;
                     a.value = (float)value; a.has_value = true;
                     a.threshold = (float)threshold; a.has_threshold = true; }
    if (detail) { a.detail = detail; a.has_detail = true; }

    return send_unsolicited(FP_MSG_DEVICE_ALERT, fp_device_alert_build(&a));
}

/* fountain_proto_ota_failed_note — OTA ended without reboot: resume normal operation.
 *
 * Takes s_ctx.lock, flips the session from negotiated-but-not-running to running
 * (fp_session_ota_failed_note) and, if that happened, fires cfg->on_ready outside the
 * lock (task_com -> EVT_SESSION_READY). Intended to be called from the OTA task
 * (ota_run) — i.e. from a context that does NOT already hold s_ctx.lock. Calling it
 * from inside cfg->on_ota (which runs under the lock in the websocket task) deadlocks.
 * Called by: ota_run / ota_start (network/ota_task.c)
 * Calls: lock/unlock, fp_session_ota_failed_note, fp_config_t.on_ready
 * Related: FP_MSG_OTA_NONE handling in fp_session_message_handle (same transition)
 */
void fountain_proto_ota_failed_note(void) {
    bool fire = false;
    lock();
    fire = fp_session_ota_failed_note(&s_ctx.session);
    unlock();
    if (fire && s_ctx.cfg->on_ready) s_ctx.cfg->on_ready(s_ctx.cfg->user);
}

/* fountain_proto_ota_status_send — enqueue an ota_status progress/result frame.
 *
 * Same lock-free producer pattern as fountain_proto_alert_send: build body
 * (target_version/state/error/error_detail optional, attempt + progress_pct always),
 * wrap, enqueue. Safe from the OTA task and from inside on_ota (no lock taken).
 * Returns false before start, on OOM or when the queue is full.
 * Called by: ota_run / ota_start (network/ota_task.c): "downloading", "applied",
 *            "failed" (+ error codes such as link_poor)
 * Calls: fp_ota_status_build, send_unsolicited
 */
bool fountain_proto_ota_status_send(const char *target_version, const char *state,
                                    uint8_t attempt, uint8_t progress_pct,
                                    const char *error, const char *error_detail) {
    if (!s_ctx.ws) return false;
    fp_ota_status_t st = {0};
    if (target_version) { st.target_version = target_version; st.has_target_version = true; }
    if (state)          { st.state = state; st.has_state = true; }
    st.attempt = attempt; st.has_attempt = true;
    st.progress_pct = progress_pct; st.has_progress_pct = true;
    if (error)        { st.error = error; st.has_error = true; }
    if (error_detail) { st.error_detail = error_detail; st.has_error_detail = true; }

    return send_unsolicited(FP_MSG_OTA_STATUS, fp_ota_status_build(&st));
}
