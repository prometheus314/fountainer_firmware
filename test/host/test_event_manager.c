// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the event manager (src/components/event_manager): the real
 * event_manager.c on the FreeRTOS mock of test/host/mocks_components. The
 * dispatch task is not scheduled; drain() runs its body until the queue is
 * empty, which makes delivery order and queue limits deterministic.
 *
 * Covers: state before init, init/start incl. allocation failures, argument
 * validation, subscribe (idempotent, 8 per event), publish with payload
 * copy, delivery order, queue-full drop accounting, the ISR variant,
 * unsubscribe (compaction, order) and callbacks that change the subscriber
 * list or publish while they are being dispatched.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "event_manager.h"
#include "tcheck.h"

/* ---- recording subscribers ------------------------------------------------ */
#define REC_MAX 64
typedef struct {
    int            who;
    system_event_t ev;
    size_t         len;
    bool           data_null;
    uint8_t        data[EVENT_MANAGER_MAX_PAYLOAD_SIZE];
    int            critical_depth;
} rec_t;
static rec_t s_rec[REC_MAX];
static int   s_nrec;

static void rec(int who, system_event_t ev, const void *data, size_t len)
{
    if (s_nrec >= REC_MAX) return;
    rec_t *r = &s_rec[s_nrec++];
    r->who = who; r->ev = ev; r->len = len; r->data_null = (data == NULL);
    r->critical_depth = g_mock_rtos.critical_depth;
    if (data && len) memcpy(r->data, data, len);
}
static void cb_a(system_event_t e, const void *d, size_t n) { rec(1, e, d, n); }
static void cb_b(system_event_t e, const void *d, size_t n) { rec(2, e, d, n); }
static void cb_c(system_event_t e, const void *d, size_t n) { rec(3, e, d, n); }

/* Eight distinct callbacks to fill one subscriber list. */
#define FILL_CB(i) static void cb_fill##i(system_event_t e, const void *d, size_t n) { rec(10 + i, e, d, n); }
FILL_CB(0) FILL_CB(1) FILL_CB(2) FILL_CB(3) FILL_CB(4) FILL_CB(5) FILL_CB(6) FILL_CB(7)
static const event_callback_t s_fill[8] = { cb_fill0, cb_fill1, cb_fill2, cb_fill3,
                                            cb_fill4, cb_fill5, cb_fill6, cb_fill7 };

/* Callback that removes itself and adds cb_c while being dispatched. */
static esp_err_t s_self_unsub_ret, s_self_sub_ret;
static void cb_self_modify(system_event_t e, const void *d, size_t n)
{
    rec(4, e, d, n);
    s_self_unsub_ret = event_manager_unsubscribe(e, cb_self_modify);
    s_self_sub_ret   = event_manager_subscribe(e, cb_c);
}

/* Callback that publishes a follow-up event from inside the dispatch. */
static esp_err_t s_republish_ret;
static void cb_republish(system_event_t e, const void *d, size_t n)
{
    rec(5, e, d, n);
    uint8_t ucCode = 7;
    s_republish_ret = event_manager_publish(EVT_PUMP_FAULT, &ucCode, 1);
}

static TaskHandle_t s_hTask;
static void drain(void) { mock_task_run(s_hTask); }

/* ---- suites ---------------------------------------------------------------- */

static void suite_before_init(void)
{
    uint8_t x = 1;
    TCHECK(event_manager_publish(EVT_SYSTEM_READY, NULL, 0) == ESP_ERR_INVALID_STATE,
           "publish before init -> INVALID_STATE");
    TCHECK(event_manager_publish_from_isr(EVT_SYSTEM_READY, &x, 1, NULL) == ESP_ERR_INVALID_STATE,
           "publish_from_isr before init -> INVALID_STATE");
    TCHECK(event_manager_subscribe(EVT_SYSTEM_READY, cb_a) == ESP_ERR_INVALID_STATE,
           "subscribe before init -> INVALID_STATE");
    TCHECK(event_manager_unsubscribe(EVT_SYSTEM_READY, cb_a) == ESP_ERR_INVALID_STATE,
           "unsubscribe before init -> INVALID_STATE");
    TCHECK(event_manager_start() == ESP_ERR_INVALID_STATE, "start before init -> INVALID_STATE");
    TCHECK(event_manager_drops_get() == 0, "no drops counted before init");
}

static void suite_init_start(void)
{
    /* Queue cannot be created. */
    g_mock_rtos.queue_create_fail = 1;
    TCHECK(event_manager_init() == ESP_ERR_NO_MEM, "init: queue allocation failure -> NO_MEM");
    TCHECK(event_manager_publish(EVT_SYSTEM_READY, NULL, 0) == ESP_ERR_INVALID_STATE,
           "still uninitialised after the failed init");

    /* Mutex cannot be created: the queue must be released again. */
    g_mock_rtos.sem_create_fail = 1;
    TCHECK(event_manager_init() == ESP_ERR_NO_MEM, "init: mutex allocation failure -> NO_MEM");
    TCHECK(g_mock_rtos.queue_deleted == 1, "queue freed again after the mutex failure");
    TCHECK(event_manager_start() == ESP_ERR_INVALID_STATE, "start refused after the failed init");

    TCHECK(event_manager_init() == ESP_OK, "init succeeds");
    TCHECK(event_manager_init() == ESP_OK, "init is idempotent");

    g_mock_rtos.task_create_fail = 1;
    TCHECK(event_manager_start() == ESP_ERR_NO_MEM, "start: task creation failure -> NO_MEM");
    TCHECK(g_mock_rtos.task_count == 0, "no task recorded after the failure");
    TCHECK(event_manager_start() == ESP_OK, "start succeeds on retry");
    TCHECK(event_manager_start() == ESP_OK, "start is idempotent");
    TCHECK(g_mock_rtos.task_count == 1, "exactly one dispatch task (%d)", g_mock_rtos.task_count);
    s_hTask = mock_task_find("event_mgr");
    TCHECK(s_hTask != NULL, "dispatch task is named event_mgr");
    if (!s_hTask) return;
    TCHECK(s_hTask->prio == EVENT_MANAGER_TASK_PRIORITY && s_hTask->stack == EVENT_MANAGER_TASK_STACK_SIZE,
           "task priority %u / stack %u from the header", (unsigned)s_hTask->prio, (unsigned)s_hTask->stack);
}

static void suite_validation(void)
{
    uint8_t buf[EVENT_MANAGER_MAX_PAYLOAD_SIZE + 1] = { 0 };
    TCHECK(event_manager_subscribe(EVENT_NONE, cb_a) == ESP_ERR_INVALID_ARG, "subscribe EVENT_NONE rejected");
    TCHECK(event_manager_subscribe(EVENT_MAX, cb_a) == ESP_ERR_INVALID_ARG, "subscribe EVENT_MAX rejected");
    TCHECK(event_manager_subscribe((system_event_t)-1, cb_a) == ESP_ERR_INVALID_ARG,
           "subscribe negative event rejected");
    TCHECK(event_manager_subscribe(EVT_SYSTEM_BOOT, NULL) == ESP_ERR_INVALID_ARG, "subscribe NULL callback rejected");
    TCHECK(event_manager_unsubscribe(EVENT_MAX, cb_a) == ESP_ERR_INVALID_ARG, "unsubscribe EVENT_MAX rejected");
    TCHECK(event_manager_unsubscribe(EVT_SYSTEM_BOOT, NULL) == ESP_ERR_INVALID_ARG,
           "unsubscribe NULL callback rejected");
    TCHECK(event_manager_unsubscribe(EVT_SYSTEM_BOOT, cb_a) == ESP_ERR_NOT_FOUND,
           "unsubscribe of an unknown callback -> NOT_FOUND");

    TCHECK(event_manager_publish(EVENT_NONE, NULL, 0) == ESP_ERR_INVALID_ARG, "publish EVENT_NONE rejected");
    TCHECK(event_manager_publish(EVENT_MAX, NULL, 0) == ESP_ERR_INVALID_ARG, "publish EVENT_MAX rejected");
    TCHECK(event_manager_publish(EVT_SYSTEM_BOOT, buf, sizeof buf) == ESP_ERR_INVALID_SIZE,
           "publish 65 bytes -> INVALID_SIZE");
    TCHECK(event_manager_publish(EVT_SYSTEM_BOOT, NULL, 1) == ESP_ERR_INVALID_ARG,
           "publish NULL payload with size 1 rejected");
    TCHECK(event_manager_publish_from_isr(EVT_SYSTEM_BOOT, buf, sizeof buf, NULL) == ESP_ERR_INVALID_SIZE,
           "publish_from_isr 65 bytes -> INVALID_SIZE");
    drain();
    TCHECK(s_nrec == 0, "rejected publishes deliver nothing");
    TCHECK(event_manager_drops_get() == 0, "rejected publishes are not counted as drops");
}

static void suite_delivery(void)
{
    s_nrec = 0;
    TCHECK(event_manager_subscribe(EVT_WLAN_CONNECTED, cb_a) == ESP_OK, "subscribe a");
    TCHECK(event_manager_subscribe(EVT_WLAN_CONNECTED, cb_b) == ESP_OK, "subscribe b");
    TCHECK(event_manager_subscribe(EVT_WLAN_CONNECTED, cb_a) == ESP_OK, "subscribing a again is accepted");
    TCHECK(event_manager_subscribe(EVT_SESSION_LOST, cb_c) == ESP_OK, "subscribe c to another event");

    uint32_t ulIp = 0xC0A8010Cu;
    TCHECK(event_manager_publish(EVT_WLAN_CONNECTED, &ulIp, sizeof ulIp) == ESP_OK, "publish with payload");
    ulIp = 0;                                  /* the queue holds a copy */
    TCHECK(s_nrec == 0, "nothing delivered before the dispatch task runs");
    drain();
    TCHECK(s_nrec == 2, "two subscribers called, no duplicate for the double subscribe (%d)", s_nrec);
    TCHECK(s_rec[0].who == 1 && s_rec[1].who == 2, "delivery in subscription order");
    uint32_t ulGot = 0;
    memcpy(&ulGot, s_rec[0].data, sizeof ulGot);
    TCHECK(s_rec[0].ev == EVT_WLAN_CONNECTED && s_rec[0].len == 4 && ulGot == 0xC0A8010Cu,
           "payload was copied at publish time (0x%08X)", (unsigned)ulGot);
    TCHECK(s_rec[0].critical_depth == 0, "callbacks run outside critical sections");

    /* No payload: NULL pointer, size 0. */
    s_nrec = 0;
    TCHECK(event_manager_publish(EVT_SESSION_LOST, NULL, 0) == ESP_OK, "publish without payload");
    drain();
    TCHECK(s_nrec == 1 && s_rec[0].who == 3 && s_rec[0].data_null && s_rec[0].len == 0,
           "empty payload arrives as NULL / 0");

    /* A non-NULL pointer with size 0 is still "no payload". */
    s_nrec = 0;
    TCHECK(event_manager_publish(EVT_SESSION_LOST, &ulIp, 0) == ESP_OK, "publish pointer with size 0");
    drain();
    TCHECK(s_nrec == 1 && s_rec[0].data_null, "size 0 hides the pointer from subscribers");

    /* Full-size payload round trip. */
    uint8_t aucBig[EVENT_MANAGER_MAX_PAYLOAD_SIZE];
    for (size_t i = 0; i < sizeof aucBig; i++) aucBig[i] = (uint8_t)(i * 3u + 1u);
    s_nrec = 0;
    TCHECK(event_manager_publish(EVT_SESSION_LOST, aucBig, sizeof aucBig) == ESP_OK, "publish 64 bytes");
    drain();
    TCHECK(s_nrec == 1 && s_rec[0].len == sizeof aucBig &&
           memcmp(s_rec[0].data, aucBig, sizeof aucBig) == 0, "64-byte payload intact");

    /* Event without subscribers: accepted, dropped silently at dispatch. */
    s_nrec = 0;
    TCHECK(event_manager_publish(EVT_LOW_MEMORY, NULL, 0) == ESP_OK, "publish without subscribers accepted");
    drain();
    TCHECK(s_nrec == 0, "no delivery for an event nobody subscribed");

    /* FIFO order across event types. */
    s_nrec = 0;
    uint8_t n1 = 1, n2 = 2, n3 = 3;
    event_manager_publish(EVT_SESSION_LOST, &n1, 1);
    event_manager_publish(EVT_WLAN_CONNECTED, &n2, 1);
    event_manager_publish(EVT_SESSION_LOST, &n3, 1);
    drain();
    TCHECK(s_nrec == 4 && s_rec[0].data[0] == 1 && s_rec[1].data[0] == 2 &&
           s_rec[2].data[0] == 2 && s_rec[3].data[0] == 3, "events are dispatched in publish order");
}

static void suite_subscriber_limit(void)
{
    for (int i = 0; i < EVENT_MANAGER_MAX_SUBSCRIBERS; i++)
        TCHECK(event_manager_subscribe(EVT_OTA_STARTED, s_fill[i]) == ESP_OK, "subscriber %d accepted", i + 1);
    TCHECK(event_manager_subscribe(EVT_OTA_STARTED, cb_a) == ESP_ERR_NO_MEM, "9th subscriber -> NO_MEM");
    TCHECK(event_manager_subscribe(EVT_OTA_STARTED, s_fill[3]) == ESP_OK,
           "re-subscribing an existing one still OK on a full list");

    s_nrec = 0;
    event_manager_publish(EVT_OTA_STARTED, NULL, 0);
    drain();
    bool bOrder = (s_nrec == 8);
    for (int i = 0; bOrder && i < 8; i++) bOrder = (s_rec[i].who == 10 + i);
    TCHECK(bOrder, "all 8 subscribers called once, in order (%d calls)", s_nrec);

    /* Remove from the middle: the list is compacted and keeps its order. */
    TCHECK(event_manager_unsubscribe(EVT_OTA_STARTED, s_fill[2]) == ESP_OK, "unsubscribe a middle entry");
    TCHECK(event_manager_unsubscribe(EVT_OTA_STARTED, s_fill[2]) == ESP_ERR_NOT_FOUND,
           "second unsubscribe -> NOT_FOUND");
    TCHECK(event_manager_subscribe(EVT_OTA_STARTED, cb_a) == ESP_OK, "freed slot is usable again");
    s_nrec = 0;
    event_manager_publish(EVT_OTA_STARTED, NULL, 0);
    drain();
    static const int aiWant[8] = { 10, 11, 13, 14, 15, 16, 17, 1 };
    bOrder = (s_nrec == 8);
    for (int i = 0; bOrder && i < 8; i++) bOrder = (s_rec[i].who == aiWant[i]);
    TCHECK(bOrder, "order after compaction: remaining first, new subscriber last");

    /* Remove first and last. */
    TCHECK(event_manager_unsubscribe(EVT_OTA_STARTED, s_fill[0]) == ESP_OK, "unsubscribe the first entry");
    TCHECK(event_manager_unsubscribe(EVT_OTA_STARTED, cb_a) == ESP_OK, "unsubscribe the last entry");
    s_nrec = 0;
    event_manager_publish(EVT_OTA_STARTED, NULL, 0);
    drain();
    TCHECK(s_nrec == 6 && s_rec[0].who == 11 && s_rec[5].who == 17, "6 subscribers left, order kept");
}

static void suite_queue_full(void)
{
    uint32_t ulDrops0 = event_manager_drops_get();
    s_nrec = 0;
    int iOk = 0;
    for (int i = 0; i < EVENT_MANAGER_QUEUE_LENGTH; i++) {
        uint8_t v = (uint8_t)i;
        if (event_manager_publish(EVT_SESSION_LOST, &v, 1) == ESP_OK) iOk++;
    }
    TCHECK(iOk == EVENT_MANAGER_QUEUE_LENGTH, "queue takes %d events", EVENT_MANAGER_QUEUE_LENGTH);
    uint8_t v = 99;
    TCHECK(event_manager_publish(EVT_SESSION_LOST, &v, 1) == ESP_ERR_TIMEOUT, "17th event -> TIMEOUT");
    TCHECK(event_manager_drops_get() == ulDrops0 + 1, "the drop is counted");
    TCHECK(event_manager_publish_from_isr(EVT_SESSION_LOST, &v, 1, NULL) == ESP_ERR_TIMEOUT,
           "ISR publish into a full queue -> TIMEOUT");
    TCHECK(event_manager_drops_get() == ulDrops0 + 2, "the ISR drop is counted too");

    drain();
    bool bSeq = (s_nrec == EVENT_MANAGER_QUEUE_LENGTH);
    for (int i = 0; bSeq && i < s_nrec; i++) bSeq = (s_rec[i].data[0] == i);
    TCHECK(bSeq, "the 16 queued events arrive complete and in order, the dropped ones do not");

    /* After draining the queue accepts events again; ISR variant delivers. */
    s_nrec = 0;
    BaseType_t xWoken = pdTRUE;
    v = 42;
    TCHECK(event_manager_publish_from_isr(EVT_SESSION_LOST, &v, 1, &xWoken) == ESP_OK, "ISR publish accepted");
    drain();
    TCHECK(s_nrec == 1 && s_rec[0].data[0] == 42, "ISR-published event delivered");
    TCHECK(event_manager_drops_get() == ulDrops0 + 2, "no further drops");
}

static void suite_callbacks_reenter(void)
{
    /* A callback changes the subscriber list of its own event. */
    TCHECK(event_manager_subscribe(EVT_OTA_FAILED, cb_self_modify) == ESP_OK, "subscribe self-modifying cb");
    TCHECK(event_manager_subscribe(EVT_OTA_FAILED, cb_b) == ESP_OK, "subscribe b behind it");
    s_nrec = 0;
    s_self_unsub_ret = s_self_sub_ret = ESP_FAIL;
    event_manager_publish(EVT_OTA_FAILED, NULL, 0);
    drain();
    TCHECK(s_self_unsub_ret == ESP_OK && s_self_sub_ret == ESP_OK,
           "unsubscribe + subscribe from inside a callback succeed");
    TCHECK(s_nrec == 2 && s_rec[0].who == 4 && s_rec[1].who == 2,
           "the dispatch in flight works on its snapshot (new subscriber not called yet)");
    s_nrec = 0;
    event_manager_publish(EVT_OTA_FAILED, NULL, 0);
    drain();
    TCHECK(s_nrec == 2 && s_rec[0].who == 2 && s_rec[1].who == 3,
           "next event: removed callback gone, added callback called");

    /* A callback publishes: the follow-up is queued and dispatched afterwards. */
    TCHECK(event_manager_subscribe(EVT_PUMP_STATE_CHANGED, cb_republish) == ESP_OK, "subscribe republishing cb");
    TCHECK(event_manager_subscribe(EVT_PUMP_STATE_CHANGED, cb_a) == ESP_OK, "subscribe a behind it");
    TCHECK(event_manager_subscribe(EVT_PUMP_FAULT, cb_b) == ESP_OK, "subscribe b to the follow-up");
    s_nrec = 0;
    s_republish_ret = ESP_FAIL;
    evt_pump_state_t stChg = { .ucOld = 1, .ucNew = 5 };
    event_manager_publish(EVT_PUMP_STATE_CHANGED, &stChg, sizeof stChg);
    drain();
    TCHECK(s_republish_ret == ESP_OK, "publish from inside a callback accepted");
    TCHECK(s_nrec == 3 && s_rec[0].who == 5 && s_rec[1].who == 1 && s_rec[2].who == 2,
           "follow-up event delivered after the current one finished");
    TCHECK(s_rec[2].ev == EVT_PUMP_FAULT && s_rec[2].data[0] == 7, "follow-up payload intact");
    TCHECK(s_rec[0].len == sizeof stChg && s_rec[0].data[0] == 1 && s_rec[0].data[1] == 5,
           "struct payload intact");
}

int main(void)
{
    mock_rtos_reset();
    suite_before_init();
    suite_init_start();
    if (s_hTask) {
        suite_validation();
        suite_delivery();
        suite_subscriber_limit();
        suite_queue_full();
        suite_callbacks_reenter();
    }
    TCHECK(g_mock_rtos.mutex_deadlocks == 0, "no mutex taken twice (%d)", g_mock_rtos.mutex_deadlocks);
    TCHECK(g_mock_rtos.critical_depth == 0, "no critical section left open");
    return tcheck_summary("test_event_manager");
}
