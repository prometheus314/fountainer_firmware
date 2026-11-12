// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Host test of fp_task.c: start-up with rollback of every partial failure, the
 * serialized TX path, the transport event sink, unsolicited senders
 * (device_alert, ota_status), the OTA-failed transition (also re-entrant from
 * inside on_ota) and the 1-s scheduler (heartbeat / report grid, slow mode,
 * liveness and session-lost edges).
 *
 * fp_task.c is compiled INTO this file (the functions under test are static)
 * against the stand-in headers in test/host/mocks. FreeRTOS objects, the
 * websocket wrapper and the clocks are recorded fakes defined below; the two
 * endless task loops are left with longjmp from the fake blocking calls.
 * Build: run_host_tests.sh. */
#include <setjmp.h>
#include <time.h>

#include "test_common.h"

/* fp_now_ms() reads the wall clock through time(); route it to the test. */
static time_t g_wall = 1718370040;
/* test_time — wall clock stand-in. */
static time_t test_time(time_t *out) { if (out) *out = g_wall; return g_wall; }
#define time(x) test_time(x)

#include "../../src/fp_task.c"

#undef time

/* ---- fake FreeRTOS ------------------------------------------------------------- */

static jmp_buf g_exit_task;      /* leaves tx_task_fn / task_fn                  */

struct mock_mutex { int depth, takes, gives; };
static struct mock_mutex g_mutex;
static struct { int created, deleted; bool fail_create; } mtx;

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    if (mtx.fail_create) return NULL;
    mtx.created++;
    memset(&g_mutex, 0, sizeof g_mutex);
    return &g_mutex;
}
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t m, TickType_t wait) {
    (void)wait; m->depth++; m->takes++; return pdTRUE;
}
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t m) {
    m->depth--; m->gives++; return pdTRUE;
}
void vSemaphoreDelete(SemaphoreHandle_t m) { (void)m; mtx.deleted++; }

#define QCAP 64
struct mock_queue { char *item[QCAP]; int count; unsigned cap; };
static struct mock_queue g_queue;
static struct {
    int  created, deleted;
    bool fail_create;
    bool sink;                 /* true: "transmit" immediately (record + free)    */
    TickType_t last_send_wait;
} q;

/* What went through the queue while q.sink was set (scheduler tests). */
#define MAXREC 2048
static struct { int tick; char type[24]; bool full, chg; double uptime; } rec[MAXREC];
static int g_nrec;
static int g_tick;             /* scheduler ticks elapsed (vTaskDelay calls)      */

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size) {
    if (q.fail_create || item_size != sizeof(char *)) return NULL;
    q.created++;
    memset(&g_queue, 0, sizeof g_queue);
    g_queue.cap = length;
    return &g_queue;
}
BaseType_t xQueueSend(QueueHandle_t h, const void *item, TickType_t wait) {
    char *json = *(char *const *)item;
    q.last_send_wait = wait;
    if (q.sink) {
        cJSON *m = cJSON_Parse(json);
        if (g_nrec < MAXREC) {
            rec[g_nrec].tick = g_tick;
            snprintf(rec[g_nrec].type, sizeof rec[g_nrec].type, "%s", t_str(m, "type"));
            const cJSON *dp = cJSON_GetObjectItemCaseSensitive(m, "dp");
            rec[g_nrec].full = t_has(dp, "Full");
            rec[g_nrec].chg = t_has(dp, "Chg");
            rec[g_nrec].uptime = t_num(m, "uptime_s", -1);
            g_nrec++;
        }
        cJSON_Delete(m);
        free(json);
        return pdTRUE;
    }
    if (h->count >= (int)h->cap) return pdFALSE;
    h->item[h->count++] = json;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t h, void *item, TickType_t wait) {
    if (h->count == 0) {
        if (wait == portMAX_DELAY) longjmp(g_exit_task, 1);   /* would block forever */
        return pdFALSE;
    }
    *(char **)item = h->item[0];
    memmove(&h->item[0], &h->item[1], (size_t)(h->count - 1) * sizeof(char *));
    h->count--;
    return pdTRUE;
}
void vQueueDelete(QueueHandle_t h) { (void)h; q.deleted++; }

struct mock_task { TaskFunction_t fn; char name[16]; uint32_t stack; void *arg;
                   UBaseType_t prio; bool deleted; };
static struct mock_task g_tasks[4];
static struct { int created, deleted; int fail_at; } tsk;   /* fail_at: 1-based */

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                       UBaseType_t prio, TaskHandle_t *out) {
    if (tsk.fail_at && tsk.created + 1 == tsk.fail_at) return pdFAIL;
    struct mock_task *t = &g_tasks[tsk.created++ % 4];
    t->fn = fn; t->stack = stack; t->arg = arg; t->prio = prio; t->deleted = false;
    snprintf(t->name, sizeof t->name, "%s", name);
    *out = t;
    return pdPASS;
}
void vTaskDelete(TaskHandle_t t) { t->deleted = true; tsk.deleted++; }

static int   g_tick_budget;                 /* task_fn runs this many ticks       */
static void (*g_tick_hook)(int tick);       /* called at the start of each tick   */
static uint32_t g_uptime_base;              /* uptime (s) before the first tick   */

void vTaskDelay(TickType_t ticks) {
    (void)ticks;
    if (g_tick >= g_tick_budget) longjmp(g_exit_task, 1);
    g_tick++;
    if (g_tick_hook) g_tick_hook(g_tick);
}
int64_t esp_timer_get_time(void) {
    return ((int64_t)g_uptime_base + g_tick) * 1000000LL + 999999;
}

/* ---- fake websocket wrapper (fp_ws.h) -------------------------------------------- */

struct fp_ws_s { int unused; };
static struct fp_ws_s g_ws;
static struct {
    bool fail_create, fail_start;
    int  created, started, restarted, destroyed;
    const fp_config_t *cfg;
    fp_ws_event_cb cb;
    void *user;
    int  sends;
    char sent_types[16][24];       /* types in the order fp_ws_send saw them     */
    int  send_pattern;             /* bit i = result of the i-th send (1 = ok)   */
} ws;

fp_ws_t *fp_ws_create(const fp_config_t *cfg, fp_ws_event_cb cb, void *user) {
    if (ws.fail_create) return NULL;
    ws.created++;
    ws.cfg = cfg; ws.cb = cb; ws.user = user;
    return &g_ws;
}
bool fp_ws_start(fp_ws_t *w) { (void)w; ws.started++; return !ws.fail_start; }
bool fp_ws_restart(fp_ws_t *w) { (void)w; ws.restarted++; return true; }
void fp_ws_destroy(fp_ws_t *w) { (void)w; ws.destroyed++; }
bool fp_ws_send(fp_ws_t *w, const char *json) {
    (void)w;
    cJSON *m = cJSON_Parse(json);
    if (ws.sends < 16)
        snprintf(ws.sent_types[ws.sends], 24, "%s", t_str(m, "type"));
    cJSON_Delete(m);
    return (ws.send_pattern >> ws.sends++) & 1;
}

/* ---- application callbacks ------------------------------------------------------- */

static struct {
    int ready, lost, alive, ota, chg_calls;
    int chg_count;                 /* what fill_changes reports                  */
    bool ota_refuses;              /* on_ota calls fountain_proto_ota_failed_note */
    int  depth_in_ota;             /* mutex depth seen inside on_ota             */
} app;

static void a_snap(cJSON *dp, const cJSON *names, void *u) {
    (void)names; (void)u; cJSON_AddNumberToObject(dp, "Full", 1);
}
static int a_chg(cJSON *dp, void *u) {
    (void)u;
    app.chg_calls++;
    if (app.chg_count > 0) cJSON_AddNumberToObject(dp, "Chg", 1);
    return app.chg_count;
}
static void a_ready(void *u) { (void)u; app.ready++; }
static void a_lost(void *u)  { (void)u; app.lost++; }
static void a_alive(void *u) { (void)u; app.alive++; }
static void a_ota(const cJSON *m, void *u) {
    (void)m; (void)u;
    app.ota++;
    app.depth_in_ota = g_mutex.depth;
    if (app.ota_refuses) fountain_proto_ota_failed_note();
}

static fp_config_t g_cfg;

/* fresh — forget everything: fakes, recorders, and the component instance. */
static void fresh(void) {
    for (int i = 0; i < g_queue.count; i++) free(g_queue.item[i]);
    memset(&g_queue, 0, sizeof g_queue);
    memset(&mtx, 0, sizeof mtx); memset(&q, 0, sizeof q); memset(&tsk, 0, sizeof tsk);
    memset(&ws, 0, sizeof ws);   memset(&app, 0, sizeof app);
    memset(&s_ctx, 0, sizeof s_ctx);
    s_slow_mode = false;
    s_tx_ok_count = 0; s_tx_fail_count = 0;
    g_nrec = 0; g_tick = 0; g_tick_budget = 0; g_tick_hook = NULL; g_uptime_base = 1000;
    ws.send_pattern = ~0;

    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.device_id = T_DID; g_cfg.serial = T_SERIAL; g_cfg.auth_kid = "1";
    g_cfg.auth_key = T_KEY; g_cfg.auth_key_len = sizeof T_KEY;
    g_cfg.fw_version = "4.44.0"; g_cfg.heartbeat_s = 30; g_cfg.report_s = 10;
    g_cfg.fill_snapshot = a_snap; g_cfg.fill_changes = a_chg; g_cfg.on_ready = a_ready;
    g_cfg.on_session_lost = a_lost; g_cfg.on_alive = a_alive; g_cfg.on_ota = a_ota;
}

/* queued_type — type of the i-th frame waiting in the TX queue ("" if none). */
static const char *queued_type(int i) {
    static char buf[24];
    buf[0] = '\0';
    if (i < g_queue.count) {
        cJSON *m = cJSON_Parse(g_queue.item[i]);
        snprintf(buf, sizeof buf, "%s", t_str(m, "type"));
        cJSON_Delete(m);
    }
    return buf;
}

/* drain — drop all queued frames. */
static void drain(void) {
    for (int i = 0; i < g_queue.count; i++) free(g_queue.item[i]);
    g_queue.count = 0;
}

/* to_running — play the server until the session is running. */
static void to_running(void) {
    ws.cb(FP_WS_CONNECTED, NULL, 0, ws.user);
    const char *ack =
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":true,"
        "\"supported_protocols\":[1,2],\"server_ts\":1,\"auth_scope\":\"control\","
        "\"auth_kid\":\"1\",\"server_nonce\":\"" T_SNONCE "\"}";
    ws.cb(FP_WS_DATA, ack, strlen(ack), ws.user);
    const char *none = "{\"v\":2,\"type\":\"ota_none\",\"ts\":1}";
    ws.cb(FP_WS_DATA, none, strlen(none), ws.user);
}

/* run_scheduler — run task_fn for `ticks` 1-s ticks, frames go to the recorder. */
static void run_scheduler(int ticks) {
    g_tick = 0; g_tick_budget = ticks; g_nrec = 0;
    q.sink = true;
    if (setjmp(g_exit_task) == 0) task_fn(&s_ctx);
    q.sink = false;
}

/* count_rec — recorded frames of a type; *ticks (optional) gets a "1,11,21" list. */
static int count_rec(const char *type, int full, char *ticks, size_t cap) {
    int n = 0;
    size_t o = 0;
    if (ticks && cap) ticks[0] = '\0';
    for (int i = 0; i < g_nrec; i++) {
        if (strcmp(rec[i].type, type) != 0) continue;
        if (full >= 0 && (int)rec[i].full != full) continue;
        if (ticks && o < cap)
            o += (size_t)snprintf(ticks + o, cap - o, "%s%d", n ? "," : "", rec[i].tick);
        n++;
    }
    return n;
}

/* ---- tests -------------------------------------------------------------------------- */

/* test_start — argument checks, creation order, rollback of each failure. */
static void test_start(void) {
    t_section("fountain_proto_start");
    fresh();
    CHECK(!fountain_proto_start(NULL), "NULL config rejected");
    fp_config_t bad = g_cfg;
    bad.auth_key = NULL;
    CHECK(!fountain_proto_start(&bad), "missing auth key rejected");
    bad = g_cfg; bad.auth_key_len = 0;
    CHECK(!fountain_proto_start(&bad), "empty auth key rejected");
    CHECK(mtx.created == 0 && ws.created == 0 && q.created == 0 && tsk.created == 0,
          "nothing was created for an invalid config");
    CHECK(!fountain_proto_recover(), "recover before start: false");
    CHECK(!fountain_proto_alert_send("c", "fault", NULL, 0, 0, NULL), "alert before start");
    CHECK(!fountain_proto_ota_status_send("1", "failed", 1, 0, NULL, NULL),
          "ota_status before start");
    CHECK(!fountain_proto_running(), "not running before start");

    /* Each stage failing: false, and everything created so far is released, so
     * a retry (next WLAN connect) starts from a clean slate. */
    static const char *stage[] = {"mutex", "ws create", "queue", "tx task", "ws start",
                                  "scheduler task"};
    for (int f = 0; f < 6; f++) {
        fresh();
        mtx.fail_create = f == 0; ws.fail_create = f == 1; q.fail_create = f == 2;
        tsk.fail_at = f == 3 ? 1 : f == 5 ? 2 : 0;
        ws.fail_start = f == 4;
        CHECK(!fountain_proto_start(&g_cfg), "failure at %s -> false", stage[f]);
        CHECK(mtx.deleted == mtx.created && q.deleted == q.created &&
              ws.destroyed == ws.created && tsk.deleted == tsk.created,
              "failure at %s: mutex %d/%d, queue %d/%d, ws %d/%d, tasks %d/%d released",
              stage[f], mtx.deleted, mtx.created, q.deleted, q.created, ws.destroyed,
              ws.created, tsk.deleted, tsk.created);
        CHECK(!s_ctx.lock && !s_ctx.ws && !s_ctx.txq && !s_ctx.task && !s_ctx.tx_task,
              "failure at %s: no stale handle left", stage[f]);
        CHECK(!fountain_proto_alert_send("c", "fault", NULL, 0, 0, NULL),
              "failure at %s: senders stay disabled", stage[f]);
        /* retry */
        mtx.fail_create = ws.fail_create = q.fail_create = ws.fail_start = false;
        tsk.fail_at = 0;
        CHECK(fountain_proto_start(&g_cfg), "retry after failure at %s succeeds", stage[f]);
    }

    fresh();
    CHECK(fountain_proto_start(&g_cfg), "start succeeds");
    CHECK(mtx.created == 1 && ws.created == 1 && q.created == 1 && tsk.created == 2 &&
          ws.started == 1, "one mutex, wrapper, queue, two tasks, client started");
    CHECK(ws.cfg == &g_cfg && ws.cb != NULL && ws.user == &s_ctx,
          "wrapper bound to the config and this instance");
    CHECK(g_queue.cap == FP_TXQ_DEPTH, "TX queue depth %d", FP_TXQ_DEPTH);
    CHECK(strcmp(g_tasks[0].name, "fp_tx") == 0 && g_tasks[0].stack == 4096 &&
          g_tasks[0].fn == tx_task_fn && g_tasks[0].arg == &s_ctx,
          "sender task is created first (before the client starts)");
    CHECK(strcmp(g_tasks[1].name, "fp_task") == 0 && g_tasks[1].stack == 8192 &&
          g_tasks[1].fn == task_fn, "scheduler task");
    CHECK(s_ctx.session.cfg == &g_cfg && s_ctx.session.send_ctx == &s_ctx,
          "session bound to config and transport context");
    CHECK(fountain_proto_recover() && ws.restarted == 1, "recover restarts the client");
}

/* test_events_and_tx — on_ws event sink and the serialized TX path. */
static void test_events_and_tx(void) {
    t_section("transport events / TX path");
    fresh();
    fountain_proto_start(&g_cfg);

    ws.cb(FP_WS_CONNECTED, NULL, 0, ws.user);
    CHECK(g_queue.count == 1 && strcmp(queued_type(0), "hello") == 0,
          "CONNECTED: hello queued");
    CHECK(ws.sends == 0, "nothing is sent from the event context itself");
    to_running();
    CHECK(fountain_proto_running() && app.ready == 1, "handshake -> running, on_ready");
    CHECK(g_queue.count == 3 && strcmp(queued_type(1), "hello") == 0 &&
          strcmp(queued_type(2), "ota_check") == 0, "second hello + ota_check queued");
    ws.cb(FP_WS_DATA, "{broken", 7, ws.user);
    CHECK(fountain_proto_running(), "invalid frame does not disturb the session");
    ws.cb(FP_WS_DISCONNECTED, NULL, 0, ws.user);
    CHECK(!fountain_proto_running(), "DISCONNECTED: not running");
    CHECK(g_mutex.depth == 0 && g_mutex.takes == g_mutex.gives && g_mutex.takes == 6,
          "every event ran under the lock, lock released (%d/%d)", g_mutex.takes,
          g_mutex.gives);

    /* Sender task: FIFO, counters, frames freed (sanitizer build checks). */
    ws.send_pattern = 0x5;                    /* ok, fail, ok */
    if (setjmp(g_exit_task) == 0) tx_task_fn(&s_ctx);
    uint32_t ok = 99, fail = 99;
    fountain_proto_tx_stats(&ok, &fail);
    CHECK(ws.sends == 3 && g_queue.count == 0, "sender drained the queue");
    CHECK(strcmp(ws.sent_types[0], "hello") == 0 && strcmp(ws.sent_types[1], "hello") == 0
          && strcmp(ws.sent_types[2], "ota_check") == 0, "frames sent in FIFO order");
    CHECK(ok == 2 && fail == 1, "tx stats: 2 sent, 1 dropped (got %u/%u)", ok, fail);
    fountain_proto_tx_stats(NULL, &fail);
    fountain_proto_tx_stats(&ok, NULL);
    fountain_proto_tx_stats(NULL, NULL);
    CHECK(ok == 2 && fail == 1, "tx stats tolerate NULL outputs");
    CHECK(g_mutex.takes == 6, "sender task never takes the session lock");

    /* Queue full: the frame is dropped and the caller told so. */
    int accepted = 0;
    for (int i = 0; i < FP_TXQ_DEPTH + 3; i++)
        accepted += fountain_proto_alert_send("code", "warning", NULL, 0, 0, NULL);
    CHECK(accepted == FP_TXQ_DEPTH && g_queue.count == FP_TXQ_DEPTH,
          "queue takes %d frames, the rest is refused", FP_TXQ_DEPTH);
    CHECK(q.last_send_wait == pdMS_TO_TICKS(1000), "enqueue waits at most 1 s");
    fountain_proto_tx_stats(&ok, &fail);
    CHECK(ok == 2 && fail == 1, "queue overflow is not counted as send failure");
    drain();
}

/* test_unsolicited — device_alert and ota_status frames. */
static void test_unsolicited(void) {
    t_section("device_alert / ota_status");
    fresh();
    fountain_proto_start(&g_cfg);

    CHECK(fountain_proto_alert_send("dry_run", "fault", "Fon_Current_Pressure", 0.5, 2.25,
                                    "no water"), "alert accepted");
    cJSON *m = cJSON_Parse(g_queue.item[0]);
    CHECK(strcmp(t_str(m, "type"), "device_alert") == 0 && t_num(m, "v", 0) == 2 &&
          strcmp(t_str(m, "serial"), T_SERIAL) == 0, "alert envelope");
    CHECK(t_num(m, "ts", 0) == 1718370040000.0, "ts = wall clock in ms");
    CHECK(strcmp(t_str(m, "code"), "dry_run") == 0 &&
          strcmp(t_str(m, "severity"), "fault") == 0 &&
          strcmp(t_str(m, "datapoint"), "Fon_Current_Pressure") == 0 &&
          t_num(m, "value", 0) == 0.5 && t_num(m, "threshold", 0) == 2.25 &&
          strcmp(t_str(m, "detail"), "no water") == 0, "alert body");
    CHECK(!t_has(m, "auth") && !t_has(m, "msg_id") && !t_has(m, "in_reply_to"),
          "alert is unsigned and uncorrelated");
    cJSON_Delete(m);
    drain();

    fountain_proto_alert_send("link_poor", "warning", NULL, 7, 8, NULL);
    m = cJSON_Parse(g_queue.item[0]);
    CHECK(m && !t_has(m, "datapoint") && !t_has(m, "value") && !t_has(m, "threshold") &&
          !t_has(m, "detail"), "no datapoint -> no value/threshold/detail");
    cJSON_Delete(m);
    drain();
    CHECK(g_mutex.takes == 0, "alerts do not take the session lock");

    CHECK(fountain_proto_ota_status_send("4.45.0", "downloading", 2, 57, NULL, NULL),
          "ota_status accepted");
    m = cJSON_Parse(g_queue.item[0]);
    CHECK(strcmp(t_str(m, "type"), "ota_status") == 0 &&
          strcmp(t_str(m, "target_version"), "4.45.0") == 0 &&
          strcmp(t_str(m, "state"), "downloading") == 0 && t_num(m, "attempt", 0) == 2 &&
          t_num(m, "progress_pct", 0) == 57 && !t_has(m, "error") &&
          !t_has(m, "error_detail"), "ota_status body without error");
    cJSON_Delete(m);
    drain();
    fountain_proto_ota_status_send(NULL, "failed", 0, 0, "link_poor", "rssi -91");
    m = cJSON_Parse(g_queue.item[0]);
    CHECK(m && !t_has(m, "target_version") && strcmp(t_str(m, "error"), "link_poor") == 0 &&
          strcmp(t_str(m, "error_detail"), "rssi -91") == 0 && t_has(m, "attempt") &&
          t_has(m, "progress_pct"), "ota_status failed: error fields, zero counters kept");
    cJSON_Delete(m);
    drain();

    /* Wall clock not set yet -> ts 0. */
    g_wall = 1599999999;
    CHECK(fp_now_ms() == 0, "clock before 2020-09-13: ts 0");
    g_wall = 0;
    CHECK(fp_now_ms() == 0, "epoch: ts 0");
    g_wall = 1600000000;
    CHECK(fp_now_ms() == 1600000000000LL, "first valid second");
    g_wall = 4102444800;                                  /* 2100-01-01 */
    CHECK(fp_now_ms() == 4102444800000LL, "no 32-bit overflow in ms");
    g_wall = 1718370040;
}

/* test_ota_note — fountain_proto_ota_failed_note, also from inside on_ota. */
static void test_ota_note(void) {
    t_section("OTA ended without reboot");
    fresh();
    fountain_proto_start(&g_cfg);
    fountain_proto_ota_failed_note();
    CHECK(!fountain_proto_running() && app.ready == 0, "not negotiated: no effect");

    ws.cb(FP_WS_CONNECTED, NULL, 0, ws.user);
    const char *ack =
        "{\"v\":1,\"type\":\"hello_ack\",\"ts\":1,\"accepted\":true,"
        "\"supported_protocols\":[1,2],\"server_ts\":1,\"auth_kid\":\"1\","
        "\"server_nonce\":\"" T_SNONCE "\"}";
    ws.cb(FP_WS_DATA, ack, strlen(ack), ws.user);
    CHECK(!fountain_proto_running(), "negotiated, waiting for the OTA decision");
    fountain_proto_ota_failed_note();
    CHECK(fountain_proto_running() && app.ready == 1, "note -> running + on_ready");
    fountain_proto_ota_failed_note();
    CHECK(app.ready == 1, "second note: on_ready not fired again");
    CHECK(g_mutex.depth == 0, "lock released");

    /* The application refuses an update synchronously inside on_ota, i.e. while
     * the event sink still holds the lock: must neither deadlock nor leave the
     * lock held (recursive mutex). */
    ws.cb(FP_WS_DISCONNECTED, NULL, 0, ws.user);
    ws.cb(FP_WS_CONNECTED, NULL, 0, ws.user);
    ws.cb(FP_WS_DATA, ack, strlen(ack), ws.user);
    app.ota_refuses = true;
    cJSON *offer = cJSON_Parse(
        "{\"v\":2,\"type\":\"ota_available\",\"ts\":5,\"target_version\":\"9\","
        "\"url\":\"https://ota.example/a.bin\",\"size\":1,\"crc32\":1,\"sha256\":\"ab\","
        "\"mandatory\":false}");
    fp_auth_message_sign(offer, T_KEY, sizeof T_KEY, "1", 1, "s2c", T_DID,
                         s_ctx.session.server_nonce, s_ctx.session.client_nonce);
    char *txt = cJSON_PrintUnformatted(offer);
    cJSON_Delete(offer);
    ws.cb(FP_WS_DATA, txt, strlen(txt), ws.user);
    free(txt);
    CHECK(app.ota == 1 && app.depth_in_ota == 1, "on_ota ran under the session lock");
    CHECK(fountain_proto_running() && app.ready == 2,
          "refusal inside on_ota switches to normal operation");
    CHECK(g_mutex.depth == 0 && g_mutex.takes == g_mutex.gives, "lock balanced afterwards");
    drain();
}

static int g_lost_at, g_back_at, g_lost2_at;   /* ticks used by hook_edges */

/* hook_edges — simulate disconnect / reconnect while the scheduler runs. */
static void hook_edges(int tick) {
    if (tick == g_lost_at || tick == g_lost2_at) s_ctx.session.running = false;
    if (tick == g_back_at) s_ctx.session.running = true;
}

/* hook_progress — frames left the device on ticks 3, 4 and 9; changes on 5, 11. */
static void hook_progress(int tick) {
    if (tick == 3 || tick == 4 || tick == 9) s_tx_ok_count++;
    app.chg_count = (tick == 5 || tick == 11) ? 1 : 0;
}

/* test_scheduler — the 1-s task: grids, slow mode, on-change, liveness, edges. */
static void test_scheduler(void) {
    t_section("scheduler (task_fn)");
    char ticks[256];

    /* Never running: silence. */
    fresh();
    fountain_proto_start(&g_cfg);
    run_scheduler(20);
    CHECK(g_nrec == 0 && app.lost == 0 && app.alive == 0 && app.chg_calls == 0,
          "idle while the session is not running");
    CHECK(g_mutex.takes == 0, "idle ticks do not take the lock");

    /* Running, normal intervals (heartbeat 30 s, report 10 s). */
    fresh();
    fountain_proto_start(&g_cfg);
    to_running();
    drain();
    int base_takes = g_mutex.takes;
    g_tick_hook = hook_progress;
    run_scheduler(61);
    int n = count_rec("heartbeat", -1, ticks, sizeof ticks);
    CHECK(n == 3 && strcmp(ticks, "1,31,61") == 0, "heartbeat every 30 s: ticks %s", ticks);
    n = count_rec("dp_report", 1, ticks, sizeof ticks);
    CHECK(n == 7 && strcmp(ticks, "1,11,21,31,41,51,61") == 0,
          "full report every 10 s: ticks %s", ticks);
    n = count_rec("dp_report", 0, ticks, sizeof ticks);
    CHECK(n == 1 && strcmp(ticks, "5") == 0,
          "on-change report only when something changed, and not on a full-report "
          "tick: ticks %s", ticks);
    CHECK(app.chg_calls == 61 - 7, "changes polled on every tick without a full report");
    CHECK(g_nrec == 11, "nothing else was sent (%d frames)", g_nrec);
    bool up_ok = true;
    for (int i = 0; i < g_nrec; i++)
        if (strcmp(rec[i].type, "heartbeat") == 0)
            up_ok &= rec[i].uptime == 1000 + rec[i].tick;
    CHECK(up_ok, "heartbeat carries the uptime in seconds");
    CHECK(app.alive == 3, "on_alive only on ticks after a frame left the device (%d)",
          app.alive);
    CHECK(app.lost == 0, "no session-lost while running");
    CHECK(g_mutex.depth == 0 && g_mutex.takes - base_takes == 61 &&
          g_mutex.takes == g_mutex.gives, "one balanced lock section per running tick");

    /* Slow mode: both on the same 60-s grid. */
    fresh();
    fountain_proto_start(&g_cfg);
    to_running();
    drain();
    fountain_proto_slow_mode_set(true);
    run_scheduler(121);
    n = count_rec("heartbeat", -1, ticks, sizeof ticks);
    CHECK(n == 3 && strcmp(ticks, "1,61,121") == 0, "slow mode heartbeat: ticks %s", ticks);
    n = count_rec("dp_report", 1, ticks, sizeof ticks);
    CHECK(n == 3 && strcmp(ticks, "1,61,121") == 0, "slow mode report: ticks %s", ticks);
    fountain_proto_slow_mode_set(false);
    run_scheduler(31);
    n = count_rec("dp_report", 1, ticks, sizeof ticks);
    CHECK(n == 4 && strcmp(ticks, "1,11,21,31") == 0, "back to the normal grid: %s", ticks);

    /* Session lost / regained edges. */
    fresh();
    fountain_proto_start(&g_cfg);
    to_running();
    drain();
    g_lost_at = 5; g_back_at = 10; g_lost2_at = 15;
    g_tick_hook = hook_edges;
    run_scheduler(30);
    CHECK(app.lost == 2, "on_session_lost once per running->stopped edge (%d)", app.lost);
    int after = 0;
    for (int i = 0; i < g_nrec; i++)
        after += (rec[i].tick >= 5 && rec[i].tick < 10) || rec[i].tick >= 15;
    CHECK(after == 0, "no periodic traffic while the session is down");
    n = count_rec("dp_report", 1, ticks, sizeof ticks);
    CHECK(strcmp(ticks, "1,11") == 0, "report grid continues after the gap: %s", ticks);

    /* Optional callbacks may be absent. */
    fresh();
    g_cfg.on_alive = NULL; g_cfg.on_session_lost = NULL; g_cfg.fill_changes = NULL;
    fountain_proto_start(&g_cfg);
    to_running();
    drain();
    g_lost_at = 3; g_back_at = 0; g_lost2_at = 0;
    g_tick_hook = hook_edges;
    s_tx_ok_count = 5;
    run_scheduler(6);
    CHECK(count_rec("heartbeat", -1, NULL, 0) == 1, "runs without optional callbacks");
}

int main(void) {
    test_start();
    test_events_and_tx();
    test_unsolicited();
    test_ota_note();
    test_scheduler();
    fresh();
    return t_done("TASK TEST");
}
