// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/device/canopen_task.c with the real CANopen core
 * (co_core.c) and the real datapoint store behind a simulated TWAI driver:
 * object dictionary glue (0x2000+i values, 0x2FFF count, 0x3000+i descriptor,
 * write-only secrets, SDO abort mapping of the dp_write errors), default
 * PDOs, EMCY on pump fault events, the RX burst budget, bus-off recovery,
 * "bus absent" pause, stalled bus-off and watchdog recovery, live/restart
 * configuration changes, master presence and the Can_* status datapoints.
 */
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "canopen_task.h"
#include "co_core.h"
#include "hal.h"
#include "datapoints.h"
#include "factory_config.h"
#include "event_manager.h"
#include "logging.h"
#include "debug.h"
#include "task_com.h"
#include "driver/twai.h"
#include "esp_timer.h"
#include "cJSON.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 5000000;

/* ---- simulated TWAI driver ---------------------------------------------------- */
#define QN 512
static struct {
    bool bInstalled, bStarted;
    int  slInstalls, slUninstalls, slStarts, slStops, slRecoveries;
    esp_err_t eInstallRet, eStartRet, eTxRet;
    twai_general_config_t stG; uint32_t ulKbps;
    twai_message_t astRx[QN]; int slRxHead, slRxTail;
    twai_message_t astTx[QN]; int slTxN;
    uint32_t ulAlerts;
    twai_status_info_t stStatus;
    int slCallsWhileUninstalled;
} can = { .eInstallRet = ESP_OK, .eStartRet = ESP_OK, .eTxRet = ESP_OK };

esp_err_t twai_driver_install(const twai_general_config_t *g, const twai_timing_config_t *t, const twai_filter_config_t *f)
{
    (void)f;
    if (can.eInstallRet != ESP_OK) return can.eInstallRet;
    if (can.bInstalled) return ESP_ERR_INVALID_STATE;
    can.bInstalled = true; can.slInstalls++; can.stG = *g; can.ulKbps = t->kbps;
    return ESP_OK;
}
esp_err_t twai_driver_uninstall(void)
{ if (!can.bInstalled) return ESP_ERR_INVALID_STATE; can.bInstalled = false; can.bStarted = false; can.slUninstalls++; return ESP_OK; }
esp_err_t twai_start(void)
{ if (!can.bInstalled) return ESP_ERR_INVALID_STATE; if (can.eStartRet != ESP_OK) return can.eStartRet; can.bStarted = true; can.slStarts++; return ESP_OK; }
esp_err_t twai_stop(void) { if (!can.bInstalled) return ESP_ERR_INVALID_STATE; can.bStarted = false; can.slStops++; return ESP_OK; }
esp_err_t twai_transmit(const twai_message_t *m, TickType_t t)
{
    (void)t;
    if (!can.bInstalled) { can.slCallsWhileUninstalled++; return ESP_ERR_INVALID_STATE; }
    if (can.eTxRet != ESP_OK) return can.eTxRet;
    if (can.slTxN < QN) can.astTx[can.slTxN++] = *m;
    return ESP_OK;
}
esp_err_t twai_receive(twai_message_t *m, TickType_t t)
{
    if (!can.bInstalled) { can.slCallsWhileUninstalled++; return ESP_ERR_INVALID_STATE; }
    if (can.slRxHead != can.slRxTail) { *m = can.astRx[can.slRxHead]; can.slRxHead = (can.slRxHead + 1) % QN; return ESP_OK; }
    if (t) g_mock_time_us += (int64_t)t * portTICK_PERIOD_MS * 1000;   /* blocking wait */
    return ESP_ERR_TIMEOUT;
}
esp_err_t twai_read_alerts(uint32_t *a, TickType_t t)
{
    (void)t;
    if (!can.bInstalled) { can.slCallsWhileUninstalled++; return ESP_ERR_INVALID_STATE; }
    *a = can.ulAlerts; can.ulAlerts = 0;
    return *a ? ESP_OK : ESP_ERR_TIMEOUT;
}
esp_err_t twai_initiate_recovery(void) { can.slRecoveries++; return ESP_OK; }
esp_err_t twai_get_status_info(twai_status_info_t *s)
{ if (!can.bInstalled) { can.slCallsWhileUninstalled++; return ESP_ERR_INVALID_STATE; } *s = can.stStatus; return ESP_OK; }

/* ---- board, identity, events, logging, dp_write path --------------------------- */
static hal_pins_t s_stPins = { .eCanTx = GPIO_NUM_5, .eCanRx = GPIO_NUM_4, .eCanStby = GPIO_NUM_21 };
static bool s_bHw = true, s_bStandby = true;
const hal_pins_t *hal_pins(void) { return &s_stPins; }
bool hal_can_available(void) { return s_bHw; }
void hal_can_standby_set(bool b) { s_bStandby = b; }

static factory_config_t s_stFc = { .hw_rev = "HW2.1" };
const factory_config_t *factory_config_get(void) { return &s_stFc; }

static event_callback_t s_pfnFault, s_pfnCleared;
esp_err_t event_manager_subscribe(system_event_t ev, event_callback_t cb)
{
    if (ev == EVT_PUMP_FAULT) s_pfnFault = cb;
    if (ev == EVT_PUMP_FAULT_CLEARED) s_pfnCleared = cb;
    return ESP_OK;
}
esp_err_t event_manager_publish(system_event_t ev, const void *d, size_t n) { (void)ev; (void)d; (void)n; return ESP_OK; }

static struct { int aslEv[1024]; int32_t aslLastArgs[4]; uint16_t usLastEv; uint8_t ucLastLvl; char acLastTxt[64]; } lg;
#define EVN(ev) (lg.aslEv[(ev) & 1023])
bool logging_is_enabled_fast(log_level_t l) { (void)l; return true; }
bool logging_emit(log_level_t l, uint8_t mod, uint16_t ev, const int32_t *args, uint8_t argc, const char *txt)
{
    (void)mod;
    EVN(ev)++; lg.usLastEv = ev; lg.ucLastLvl = (uint8_t)l;
    for (int i = 0; i < 4; i++) lg.aslLastArgs[i] = (args && i < argc) ? args[i] : 0;
    snprintf(lg.acLastTxt, sizeof lg.acLastTxt, "%s", txt ? txt : "");
    return true;
}
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{ (void)t; (void)l; (void)tag; (void)file; (void)line; (void)fmt; }

/* Same contract as the firmware's dp_write entry: validated batch write,
 * "applied" or "rejected" + errors{name: code}. */
static int s_slDpWrites;
void task_com_apply_dp_write(const cJSON *dp, cJSON *res)
{
    s_slDpWrites++;
    cJSON *errs = cJSON_CreateObject();
    bool bPersisted = true;
    if (dp_write_batch(dp, errs, &bPersisted)) {
        cJSON_AddStringToObject(res, "status", "applied");
        cJSON_Delete(errs);
    } else {
        cJSON_AddStringToObject(res, "status", "rejected");
        cJSON_AddItemToObject(res, "errors", errs);
    }
}

/* ---- helpers -------------------------------------------------------------------- */
static uint8_t s_ucNode = 3;

static void rx_push(uint32_t id, const uint8_t *d, uint8_t dlc, bool bExtd)
{
    twai_message_t m; memset(&m, 0, sizeof m);
    m.identifier = id; m.data_length_code = dlc; m.extd = bExtd;
    if (d) memcpy(m.data, d, dlc > 8 ? 8 : dlc);
    can.astRx[can.slRxTail] = m; can.slRxTail = (can.slRxTail + 1) % QN;
}
static esp_err_t cycles(int n) { esp_err_t e = ESP_OK; for (int i = 0; i < n; i++) e = canopen_task_cycle(NULL); return e; }
/* Run for at least ms milliseconds (a stopped driver does not block: advance by hand). */
static esp_err_t run_ms(int ms)
{
    int64_t end = g_mock_time_us + (int64_t)ms * 1000; esp_err_t e = ESP_OK;
    while (g_mock_time_us < end) {
        int64_t t0 = g_mock_time_us;
        e = canopen_task_cycle(NULL);
        if (g_mock_time_us == t0) g_mock_time_us += 10000;
    }
    return e;
}
static void tx_clear(void) { can.slTxN = 0; }
static const twai_message_t *tx_last(uint32_t id)
{
    for (int i = can.slTxN - 1; i >= 0; i--) if (can.astTx[i].identifier == id) return &can.astTx[i];
    return NULL;
}
static int tx_count(uint32_t id) { int n = 0; for (int i = 0; i < can.slTxN; i++) if (can.astTx[i].identifier == id) n++; return n; }

/* Expedited SDO upload; returns the response frame (NULL if none). */
static const twai_message_t *sdo_upload(uint16_t idx, uint8_t sub)
{
    uint8_t d[8] = { 0x40, (uint8_t)idx, (uint8_t)(idx >> 8), sub, 0, 0, 0, 0 };
    tx_clear();
    rx_push(0x600u + s_ucNode, d, 8, false);
    cycles(1);
    return tx_last(0x580u + s_ucNode);
}
/* Expedited SDO download of 1, 2 or 4 bytes. */
static const twai_message_t *sdo_download(uint16_t idx, uint8_t sub, const void *pv, int len)
{
    uint8_t d[8] = { (uint8_t)(0x23 | ((4 - len) << 2)), (uint8_t)idx, (uint8_t)(idx >> 8), sub, 0, 0, 0, 0 };
    memcpy(&d[4], pv, (size_t)len);
    tx_clear();
    rx_push(0x600u + s_ucNode, d, 8, false);
    cycles(1);
    return tx_last(0x580u + s_ucNode);
}
static uint32_t abort_code(const twai_message_t *m)
{ return (m && m->data[0] == 0x80) ? co_get_u32(&m->data[4]) : 0; }
#define IDX(dp)  ((uint16_t)(0x2000u + DP_ID_##dp))
#define DESC(dp) ((uint16_t)(0x3000u + DP_ID_##dp))

/* ---- tests ---------------------------------------------------------------------- */
static void test_no_hardware(void)
{
    s_bHw = false;
    DP_REF(Can_State) = 9;
    TCHECK(canopen_init() && DP_REF(Can_State) == 0 && can.slInstalls == 0, "no transceiver: init ok, Can_State 0, no driver");
    TCHECK(cycles(3) == ESP_OK && can.slInstalls == 0 && !s_pfnFault, "no transceiver: cycle is a no-op");
    TCHECK(canopen_recover() && can.slInstalls == 0, "no transceiver: recover is a no-op");
    s_bHw = true;
}

static void test_start(void)
{
    DP_REF(Can_Enabled) = 0;
    TCHECK(canopen_init() && can.slInstalls == 0 && s_pfnFault && s_pfnCleared, "disabled: no driver, fault events subscribed");
    run_ms(1500);
    TCHECK(can.slInstalls == 0 && s_bStandby, "disabled: stays stopped, transceiver in standby");

    DP_REF(Can_Enabled) = 1;
    can.eInstallRet = ESP_FAIL;
    int e0 = EVN(LOG_EVT_CAN_DRIVER_ERROR);
    run_ms(2100);
    TCHECK(can.slInstalls == 0 && EVN(LOG_EVT_CAN_DRIVER_ERROR) - e0 >= 2 && DP_REF(Can_State) == 0,
           "driver install fails: retried every second, Can_State 0");
    can.eInstallRet = ESP_OK; can.eStartRet = ESP_FAIL;
    run_ms(1100);
    TCHECK(can.slInstalls >= 1 && can.slUninstalls == can.slInstalls && !can.bInstalled, "start fails: driver uninstalled again");
    can.eStartRet = ESP_OK;
    tx_clear();
    run_ms(1100);
    TCHECK(can.bInstalled && can.bStarted && !s_bStandby, "enabled: driver installed + started, transceiver active");
    TCHECK(can.ulKbps == 250 && can.stG.tx_io == GPIO_NUM_5 && can.stG.rx_io == GPIO_NUM_4 && can.stG.mode == TWAI_MODE_NORMAL &&
           can.stG.rx_queue_len == 32, "250 kbit/s, TX IO5, RX IO4, normal mode");
    const twai_message_t *b = tx_last(0x700u + s_ucNode);
    TCHECK(tx_count(0x700u + s_ucNode) >= 1 && can.astTx[0].identifier == 0x703 && can.astTx[0].data_length_code == 1 &&
           can.astTx[0].data[0] == 0x00, "boot-up message 0x703 [00] is the first frame");
    (void)b;
    run_ms(1100);
    TCHECK(DP_REF(Can_State) == 2 && DP_REF(Can_Nmt_State) == 127, "Can_State PREOP, Can_Nmt_State 127");
    tx_clear();
    run_ms(2050);
    b = tx_last(0x703);
    TCHECK(tx_count(0x703) == 2 && b && b->data[0] == 0x7F, "heartbeat every 1000 ms with the NMT state (%d in 2 s)", tx_count(0x703));
}

static void test_od_read(void)
{
    const twai_message_t *r = sdo_upload(0x2FFF, 0);
    TCHECK(r && r->data[0] == 0x4B && co_get_u16(&r->data[4]) == DP_COUNT, "0x2FFF: number of datapoints (%d)", (int)DP_COUNT);
    TCHECK(abort_code(sdo_upload(0x2FFF, 1)) == CO_ABORT_NO_SUBINDEX, "0x2FFF sub 1: no such subindex");

    DP_REF(Fon_Min_Pressure) = 2.0f;
    r = sdo_upload(IDX(Fon_Min_Pressure), 0);
    float f = 0; if (r) memcpy(&f, &r->data[4], 4);
    TCHECK(r && r->data[0] == 0x43 && f == 2.0f, "F32 datapoint: 4 bytes little endian (%.2f)", f);
    DP_REF(Can_Bitrate) = 250;
    r = sdo_upload(IDX(Can_Bitrate), 0);
    TCHECK(r && r->data[0] == 0x4B && co_get_u16(&r->data[4]) == 250, "U16 datapoint: 2 bytes");
    DP_REF(Fon_Current_State) = 3;
    r = sdo_upload(IDX(Fon_Current_State), 0);
    TCHECK(r && r->data[0] == 0x4F && r->data[4] == 3, "U8/ENUM datapoint: 1 byte");
    TCHECK(abort_code(sdo_upload(IDX(Fon_Min_Pressure), 1)) == CO_ABORT_NO_SUBINDEX, "datapoint sub 1: no such subindex");
    TCHECK(abort_code(sdo_upload((uint16_t)(0x2000u + DP_COUNT), 0)) == CO_ABORT_NO_OBJECT, "index behind the catalog: no object");
    TCHECK(abort_code(sdo_upload(0x2FFE, 0)) == CO_ABORT_NO_OBJECT, "gap below 0x2FFF: no object");

    /* strings: value length = text length (segmented when > 4 bytes) */
    snprintf(DP_REF(Network_SSID), sizeof DP_REF(Network_SSID), "abc");
    r = sdo_upload(IDX(Network_SSID), 0);
    TCHECK(r && r->data[0] == 0x47 && !memcmp(&r->data[4], "abc", 3), "short string: expedited, 3 bytes");
    snprintf(DP_REF(Network_SSID), sizeof DP_REF(Network_SSID), "testnet-0123");
    r = sdo_upload(IDX(Network_SSID), 0);
    TCHECK(r && r->data[0] == 0x41 && co_get_u32(&r->data[4]) == 12, "longer string: segmented upload announced with 12 bytes");
    run_ms(1200);                               /* let the unfinished transfer time out */

    /* secrets never leave the device */
    snprintf(DP_REF(Network_Password), sizeof DP_REF(Network_Password), "topsecret");
    TCHECK(abort_code(sdo_upload(IDX(Network_Password), 0)) == CO_ABORT_WRITE_ONLY, "Network_Password: read refused (write only)");
    TCHECK(abort_code(sdo_upload(IDX(Backup_Password), 0)) == CO_ABORT_WRITE_ONLY, "Backup_Password: read refused (write only)");
    r = sdo_upload(DESC(Network_Password), 3);
    TCHECK(r && r->data[4] == DP_WO, "descriptor reports the password as write-only");

    /* descriptor record */
    r = sdo_upload(DESC(Fon_Min_Pressure), 0);
    TCHECK(r && r->data[0] == 0x4F && r->data[4] == 3, "descriptor sub 0 = 3");
    r = sdo_upload(DESC(Fon_Min_Pressure), 1);
    TCHECK(r && r->data[0] == 0x41 && co_get_u32(&r->data[4]) == strlen("Fon_Min_Pressure"), "descriptor sub 1: name length");
    run_ms(1200);
    r = sdo_upload(DESC(Fon_Min_Pressure), 2);
    TCHECK(r && r->data[4] == DP_F32, "descriptor sub 2: type");
    r = sdo_upload(DESC(Fon_Min_Pressure), 3);
    TCHECK(r && r->data[4] == DP_RW, "descriptor sub 3: access");
    TCHECK(abort_code(sdo_upload(DESC(Fon_Min_Pressure), 4)) == CO_ABORT_NO_SUBINDEX, "descriptor sub 4: no such subindex");
    TCHECK(abort_code(sdo_upload((uint16_t)(0x3000u + DP_COUNT), 0)) == CO_ABORT_NO_OBJECT, "descriptor behind the catalog: no object");
}

static void test_od_write(void)
{
    float f = 1.5f; uint8_t u8; uint16_t u16; uint32_t u32;
    int w0 = s_slDpWrites, l0 = EVN(LOG_EVT_CAN_SDO_WRITE);
    const twai_message_t *r = sdo_download(IDX(Fon_Min_Pressure), 0, &f, 4);
    TCHECK(r && r->data[0] == 0x60 && DP_REF(Fon_Min_Pressure) == 1.5f && s_slDpWrites == w0 + 1,
           "F32 write through the validated dp_write path");
    TCHECK(EVN(LOG_EVT_CAN_SDO_WRITE) == l0 + 1 && lg.ucLastLvl == LOG_LEVEL_INFO && lg.aslLastArgs[0] == IDX(Fon_Min_Pressure) &&
           lg.aslLastArgs[2] == 0 && !strcmp(lg.acLastTxt, "Fon_Min_Pressure"), "write logged with index and name");

    f = 99.0f;
    TCHECK(abort_code(sdo_download(IDX(Fon_Min_Pressure), 0, &f, 4)) == CO_ABORT_VALUE_RANGE && DP_REF(Fon_Min_Pressure) == 1.5f,
           "out of range: abort 0x06090030, value unchanged");
    TCHECK(lg.ucLastLvl == LOG_LEVEL_WARN && (uint32_t)lg.aslLastArgs[2] == CO_ABORT_VALUE_RANGE, "rejected write logged as WARN with the abort code");
    f = DP_REF(Fon_Max_Pressure) + 0.5f;
    TCHECK(abort_code(sdo_download(IDX(Fon_Min_Pressure), 0, &f, 4)) == CO_ABORT_PARAM_INCOMPAT && DP_REF(Fon_Min_Pressure) == 1.5f,
           "cross-field constraint (Min above Max): abort 0x06040043");
    u16 = 7;
    TCHECK(abort_code(sdo_download(IDX(Fon_Min_Pressure), 0, &u16, 2)) == CO_ABORT_TYPE_TOO_LOW, "2 bytes for an F32: length too low");
    u32 = 7;
    TCHECK(abort_code(sdo_download(IDX(Can_Bitrate), 0, &u32, 4)) == CO_ABORT_TYPE_TOO_HIGH, "4 bytes for a U16: length too high");
    w0 = s_slDpWrites;
    u32 = 1;
    TCHECK(abort_code(sdo_download(IDX(System_Uptime), 0, &u32, 4)) == CO_ABORT_READ_ONLY && s_slDpWrites == w0,
           "read-only datapoint: refused before the dp_write path");
    TCHECK(abort_code(sdo_download(0x2FFF, 0, &u16, 2)) == CO_ABORT_READ_ONLY, "0x2FFF is read-only");
    u8 = 1;
    TCHECK(abort_code(sdo_download(DESC(Fon_Min_Pressure), 2, &u8, 1)) == CO_ABORT_READ_ONLY, "descriptor is read-only");
    TCHECK(abort_code(sdo_download((uint16_t)(0x2000u + DP_COUNT), 0, &u8, 1)) == CO_ABORT_NO_OBJECT, "write behind the catalog: no object");
    TCHECK(abort_code(sdo_download(IDX(Fon_Pump_Command), 1, &u8, 1)) == CO_ABORT_NO_SUBINDEX, "write to sub 1: no such subindex");

    /* command points used by the CAN control path */
    u8 = 3;
    r = sdo_download(IDX(Fon_Pump_Command), 0, &u8, 1);
    TCHECK(r && r->data[0] == 0x60 && DP_REF(Fon_Pump_Command) == 3, "Fon_Pump_Command written (consumed by the pump cycle)");
    u8 = 9;
    TCHECK(abort_code(sdo_download(IDX(Fon_Pump_Command), 0, &u8, 1)) == CO_ABORT_VALUE_RANGE && DP_REF(Fon_Pump_Command) == 3,
           "Fon_Pump_Command 9: out of range");
    DP_REF(Fon_Pump_Command) = 0;
    u8 = 1;
    r = sdo_download(IDX(Can_Loopback), 0, &u8, 1);
    TCHECK(r && r->data[0] == 0x60 && DP_REF(Can_Loopback) == 1, "BOOL write");
    DP_REF(Can_Loopback) = 0;
    int16_t s16 = -250;
    r = sdo_download(IDX(Fon_Sensor_Offset), 0, &s16, 2);
    TCHECK(r && r->data[0] == 0x60 && DP_REF(Fon_Sensor_Offset) == -250, "negative I16 write");
    DP_REF(Fon_Sensor_Offset) = 0;
    f = 2.0f; sdo_download(IDX(Fon_Min_Pressure), 0, &f, 4);
}

static void test_pdo_and_emcy(void)
{
    const uint8_t start[2] = { 0x01, 0x00 };    /* NMT start, all nodes */
    DP_REF(Fon_Current_Pressure) = 2.75f; DP_REF(Fon_Current_State) = 2; DP_REF(Fon_Relay_Output) = 1; DP_REF(Fon_Fault_Code) = 0;
    tx_clear();
    rx_push(0x000, start, 2, false);
    run_ms(1100);
    TCHECK(DP_REF(Can_State) == 3 && DP_REF(Can_Nmt_State) == 5, "NMT start: OPERATIONAL");
    const twai_message_t *p = tx_last(0x180u + s_ucNode);
    float f = 0; if (p) memcpy(&f, p->data, 4);
    TCHECK(p && p->data_length_code == 7 && f == 2.75f && p->data[4] == 2 && p->data[5] == 1 && p->data[6] == 0,
           "TPDO1: pressure, state, relay, fault");
    TCHECK(tx_count(0x280u + s_ucNode) >= 1 && tx_count(0x380u + s_ucNode) >= 1 && tx_count(0x480u + s_ucNode) >= 1,
           "TPDO2..4 are sent as well");

    /* on-change transmission of TPDO1 */
    run_ms(300);
    tx_clear();
    DP_REF(Fon_Relay_Output) = 0;
    run_ms(250);
    p = tx_last(0x183);
    TCHECK(p && p->data[5] == 0, "TPDO1 follows a change of the relay output");

    /* RPDO1: fault acknowledge + event label through the dp_write path */
    const uint8_t rp[2] = { 1, 7 };
    DP_REF(Fon_Fault_Ack) = 0; DP_REF(Fon_Event_Label) = 0;
    rx_push(0x200u + s_ucNode, rp, 2, false);
    cycles(1);
    TCHECK(DP_REF(Fon_Fault_Ack) == 1 && DP_REF(Fon_Event_Label) == 7, "RPDO1 writes Fon_Fault_Ack and Fon_Event_Label");
    DP_REF(Fon_Fault_Ack) = 0;

    /* pump fault -> EMCY */
    uint8_t code = 4;
    DP_REF(Fon_Current_State) = 5;
    tx_clear();
    s_pfnFault(EVT_PUMP_FAULT, &code, 1);
    cycles(1);
    const twai_message_t *e = tx_last(0x080u + s_ucNode);
    TCHECK(e && e->data_length_code == 8 && co_get_u16(e->data) == 0xFF04 && e->data[2] == 0x81 && e->data[3] == 4 && e->data[4] == 5,
           "pump fault: EMCY 0xFF04, error register 0x81, fault code + pump state");
    TCHECK(tx_count(0x183) >= 1, "pump fault also forces TPDO1 out");
    const twai_message_t *r = sdo_upload(0x1001, 0);
    TCHECK(r && r->data[4] == 0x81, "error register 0x1001 = 0x81 while the fault is latched");
    tx_clear();
    s_pfnCleared(EVT_PUMP_FAULT_CLEARED, NULL, 0);
    cycles(1);
    e = tx_last(0x083);
    TCHECK(e && co_get_u16(e->data) == 0x0000 && e->data[2] == 0x00, "fault cleared: EMCY error reset, register 0");
    tx_clear();
    cycles(3);
    TCHECK(tx_count(0x083) == 0, "no EMCY without a pending event");
    s_pfnFault(EVT_PUMP_FAULT, NULL, 0);
    cycles(1);
    e = tx_last(0x083);
    TCHECK(e && co_get_u16(e->data) == 0xFF00, "fault event without payload: code 0, no crash");
    s_pfnCleared(EVT_PUMP_FAULT_CLEARED, NULL, 0);
    cycles(1);
    run_ms(1100);
    TCHECK(DP_REF(Can_Emcy_Count) == 4 && DP_REF(Can_Pdo_Rx_Count) == 1 && DP_REF(Can_Pdo_Tx_Count) > 4,
           "counters: 4 EMCY, 1 RPDO, TPDOs (%u)", (unsigned)DP_REF(Can_Pdo_Tx_Count));
}

/* More frames queued than one cycle's burst budget: every frame must be
 * processed (none taken out of the queue and dropped). */
static void test_rx_burst(void)
{
    const uint8_t req[8] = { 0x40, 0xFF, 0x2F, 0x00, 0, 0, 0, 0 };
    run_ms(1100);
    uint32_t ulRx0 = DP_REF(Can_Rx_Frames), ulSdo0 = DP_REF(Can_Sdo_Count);
    tx_clear();
    for (int i = 0; i < 100; i++) rx_push(0x603, req, 8, false);
    cycles(1);
    int n1 = tx_count(0x583);
    cycles(6);
    /* The mock clock does not advance while frames are queued, so one cycle
     * may drain several bursts; on the target the 10-ms period ends it. */
    TCHECK(n1 >= 32, "one cycle handles at least one full burst (%d responses)", n1);
    TCHECK(tx_count(0x583) == 100, "100 queued SDO requests -> 100 responses (%d)", tx_count(0x583));
    run_ms(1100);
    TCHECK(DP_REF(Can_Rx_Frames) - ulRx0 == 100 && DP_REF(Can_Sdo_Count) - ulSdo0 == 100,
           "Can_Rx_Frames / Can_Sdo_Count count all 100 (%u/%u)", (unsigned)(DP_REF(Can_Rx_Frames) - ulRx0),
           (unsigned)(DP_REF(Can_Sdo_Count) - ulSdo0));

    /* extended frames are ignored but do not swallow their neighbours */
    tx_clear();
    for (int i = 0; i < 70; i++) rx_push(i % 2 ? 0x603 : 0x18FF0603u, req, 8, (i % 2) == 0);
    cycles(6);
    TCHECK(tx_count(0x583) == 35, "35 standard requests between 35 extended frames: 35 responses (%d)", tx_count(0x583));

    /* frames for other nodes and an oversized DLC do no harm */
    const uint8_t junk[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    tx_clear();
    rx_push(0x604, req, 8, false);
    rx_push(0x603, junk, 15, false);
    cycles(2);
    TCHECK(tx_count(0x584) == 0 && tx_count(0x583) == 1 && abort_code(tx_last(0x583)) != 0,
           "foreign node ignored, garbage request answered with an abort");
}

static void test_master_presence(void)
{
    const uint8_t req[8] = { 0x40, 0xFF, 0x2F, 0x00, 0, 0, 0, 0 };
    DP_REF(Can_Master_Timeout_Ms) = 2000;
    rx_push(0x603, req, 8, false);
    run_ms(1100);
    TCHECK(DP_REF(Can_Master_Active) == 1 && DP_REF(Can_Master_Age_S) <= 1, "SDO request: master active");
    int l0 = EVN(LOG_EVT_CAN_MASTER);
    run_ms(3000);
    TCHECK(DP_REF(Can_Master_Active) == 0 && DP_REF(Can_Master_Age_S) >= 3 && EVN(LOG_EVT_CAN_MASTER) == l0 + 1,
           "no frame for 3 s (timeout 2 s): master lost, logged once");
    DP_REF(Can_Master_Timeout_Ms) = 5000;
}

static void test_config_changes(void)
{
    int i0 = can.slInstalls;
    /* heartbeat: applied live, no driver restart */
    DP_REF(Can_Heartbeat_Ms) = 200;
    run_ms(1100);
    tx_clear();
    run_ms(1000);
    TCHECK(can.slInstalls == i0 && tx_count(0x703) >= 4 && tx_count(0x703) <= 6,
           "heartbeat 200 ms applied without a restart (%d in 1 s)", tx_count(0x703));
    DP_REF(Can_Heartbeat_Ms) = 0;
    run_ms(1100);
    tx_clear();
    run_ms(1500);
    TCHECK(tx_count(0x703) == 0, "heartbeat 0: producer off");
    DP_REF(Can_Heartbeat_Ms) = 1000;
    run_ms(1100);

    /* node id: driver + core restart, boot-up under the new id */
    uint32_t ulRx0 = DP_REF(Can_Rx_Frames);
    tx_clear();
    DP_REF(Can_Node_Id) = 5;
    run_ms(1200);
    s_ucNode = 5;
    const twai_message_t *pBoot = NULL;
    for (int i = 0; i < can.slTxN && !pBoot; i++) if (can.astTx[i].identifier == 0x705) pBoot = &can.astTx[i];
    TCHECK(can.slInstalls == i0 + 1 && pBoot && pBoot->data_length_code == 1 && pBoot->data[0] == 0,
           "node id 5: restart, first frame under the new id is the boot-up 0x705 [00]");
    TCHECK(lg.aslEv[LOG_EVT_CAN_STOPPED & 1023] >= 1, "restart logged");
    const twai_message_t *r = sdo_upload(0x2FFF, 0);
    TCHECK(r && r->identifier == 0x585, "SDO server answers under the new node id");
    run_ms(1100);
    TCHECK(DP_REF(Can_Rx_Frames) > ulRx0, "frame counters stay monotonic across the restart (%u > %u)",
           (unsigned)DP_REF(Can_Rx_Frames), (unsigned)ulRx0);
    TCHECK(DP_REF(Can_State) == 2, "after the restart the node is pre-operational again");

    /* loopback self-test mode */
    DP_REF(Can_Loopback) = 1;
    run_ms(1200);
    TCHECK(can.slInstalls == i0 + 2 && can.stG.mode == TWAI_MODE_NO_ACK, "Can_Loopback: restart in NO_ACK mode");
    DP_REF(Can_Loopback) = 0;
    run_ms(1200);
    TCHECK(can.stG.mode == TWAI_MODE_NORMAL, "back to normal mode");

    /* unsupported bitrate: stays stopped and keeps retrying, recovers with a valid one */
    int e0 = EVN(LOG_EVT_CAN_DRIVER_ERROR);
    DP_REF(Can_Bitrate) = 123;
    run_ms(2200);
    TCHECK(!can.bInstalled && EVN(LOG_EVT_CAN_DRIVER_ERROR) > e0 && DP_REF(Can_State) == 0 && s_bStandby,
           "unsupported bitrate: driver stopped, error logged, transceiver in standby");
    DP_REF(Can_Bitrate) = 500;
    run_ms(1200);
    TCHECK(can.bInstalled && can.ulKbps == 500, "valid bitrate 500: running again");
    DP_REF(Can_Bitrate) = 250;
    run_ms(1200);

    /* disable / enable */
    DP_REF(Can_Enabled) = 0;
    run_ms(1200);
    TCHECK(!can.bInstalled && s_bStandby, "Can_Enabled 0: driver stopped, transceiver in standby");
    run_ms(1100);
    TCHECK(DP_REF(Can_State) == 0 && DP_REF(Can_Master_Active) == 0 && DP_REF(Can_Master_Age_S) == 0xFFFFFFFFu,
           "stopped: Can_State 0, master age unknown");
    TCHECK(can.slCallsWhileUninstalled == 0, "no driver call while it is not installed");
    DP_REF(Can_Enabled) = 1;
    run_ms(1200);
    TCHECK(can.bInstalled && !s_bStandby, "Can_Enabled 1: running again");
}

static void test_bus_off(void)
{
    const uint8_t req[8] = { 0x40, 0xFF, 0x2F, 0x00, 0, 0, 0, 0 };
    run_ms(1100);
    uint16_t usOff0 = DP_REF(Can_Bus_Off_Count);
    int r0 = can.slRecoveries, s0 = can.slStarts, i0 = can.slInstalls;

    /* a frame arrived since the last bus-off: plain recovery */
    rx_push(0x600u + s_ucNode, req, 8, false);
    cycles(1);
    can.ulAlerts = TWAI_ALERT_BUS_OFF;
    tx_clear();
    TCHECK(cycles(1) == ESP_OK && can.slRecoveries == r0 + 1, "bus-off: recovery initiated");
    int n0 = can.slTxN;
    run_ms(500);
    TCHECK(can.slTxN == n0, "bus-off: nothing is transmitted");
    run_ms(700);
    TCHECK(DP_REF(Can_State) == 5 && DP_REF(Can_Bus_Off_Count) == usOff0 + 1, "Can_State BUS_OFF, counter + 1");
    TCHECK(cycles(1) == ESP_OK, "bus-off shorter than 3 s: cycle still reports ok");
    run_ms(2000);
    TCHECK(cycles(1) == ESP_FAIL, "bus-off stalled for > 3 s: cycle reports failure (watchdog channel starves)");

    /* watchdog recovery: full driver restart */
    TCHECK(canopen_recover() && can.slInstalls == i0 + 1 && can.bInstalled && can.bStarted, "recover: driver reinstalled");
    TCHECK(cycles(1) == ESP_OK, "after the recovery the cycle is healthy again");

    /* regular recovery path */
    rx_push(0x600u + s_ucNode, req, 8, false);
    cycles(1);
    s0 = can.slStarts;
    can.ulAlerts = TWAI_ALERT_BUS_OFF;
    cycles(1);
    can.ulAlerts = TWAI_ALERT_BUS_RECOVERED;
    tx_clear();
    TCHECK(cycles(1) == ESP_OK && can.slStarts == s0 + 1, "bus recovered: controller restarted");
    run_ms(1100);
    TCHECK(DP_REF(Can_State) == 2 && tx_count(0x700u + s_ucNode) >= 1, "bus recovered: pre-operational, heartbeat back");

    /* bus absent: 5 bus-offs in a row without a single received frame
     * (a received frame first, so that the streak starts from one) */
    rx_push(0x600u + s_ucNode, req, 8, false);
    cycles(1);
    i0 = can.slInstalls;
    int u0 = can.slUninstalls, l0 = EVN(LOG_EVT_CAN_BUS_OFF);
    for (int i = 0; i < 5 && can.bInstalled; i++) {
        can.ulAlerts = TWAI_ALERT_BUS_OFF;
        cycles(1);
        if (!can.bInstalled) break;
        can.ulAlerts = TWAI_ALERT_BUS_RECOVERED;
        cycles(1);
    }
    TCHECK(!can.bInstalled && can.slUninstalls == u0 + 1 && s_bStandby && DP_REF(Can_State) == 5,
           "5 bus-offs without RX: driver paused, transceiver in standby, Can_State BUS_OFF");
    TCHECK(EVN(LOG_EVT_CAN_BUS_OFF) - l0 == 5 && lg.aslEv[LOG_EVT_CAN_STOPPED & 1023] > 0, "bus-off records, last one announces the pause");
    run_ms(29000);
    TCHECK(!can.bInstalled && can.slInstalls == i0 && DP_REF(Can_State) == 5, "no restart during the 30-s hold");
    TCHECK(cycles(1) == ESP_OK, "paused driver: cycle reports ok (no watchdog escalation)");
    run_ms(2100);
    TCHECK(can.bInstalled && can.slInstalls == i0 + 1, "after 30 s the driver starts again");
    run_ms(1100);
    TCHECK(DP_REF(Can_State) == 2, "restarted: pre-operational");

    /* recover during the pause clears it */
    for (int i = 0; i < 5 && can.bInstalled; i++) {
        can.ulAlerts = TWAI_ALERT_BUS_OFF;
        cycles(1);
        if (!can.bInstalled) break;
        can.ulAlerts = TWAI_ALERT_BUS_RECOVERED;
        cycles(1);
    }
    TCHECK(!can.bInstalled, "precondition: paused again");
    TCHECK(canopen_recover() && can.bInstalled, "recover during the pause restarts at once");
    DP_REF(Can_Enabled) = 0;
    run_ms(1200);
    TCHECK(canopen_recover() && !can.bInstalled, "recover while disabled: true, stays stopped");
    DP_REF(Can_Enabled) = 1;
    run_ms(1200);

    /* driver/bus error counters are summed up */
    uint32_t e0 = DP_REF(Can_Bus_Errors);
    can.stStatus.bus_error_count = 7; can.stStatus.tx_failed_count = 3;
    run_ms(1100);
    TCHECK(DP_REF(Can_Bus_Errors) == e0 + 10, "Can_Bus_Errors includes the driver's error counters");
    can.stStatus.bus_error_count = 0; can.stStatus.tx_failed_count = 0;
    run_ms(1100);

    /* TX queue full: frames are refused, counted as errors, no crash */
    e0 = DP_REF(Can_Bus_Errors);
    can.eTxRet = ESP_ERR_TIMEOUT;
    run_ms(2200);
    can.eTxRet = ESP_OK;
    run_ms(1100);
    TCHECK(DP_REF(Can_Bus_Errors) > e0, "failed transmissions count as bus errors");
}

int main(void)
{
    dp_init(NULL);
    test_no_hardware();
    test_start();
    test_od_read();
    test_od_write();
    test_pdo_and_emcy();
    test_rx_burst();
    test_master_presence();
    test_config_changes();
    test_bus_off();
    return tcheck_summary("canopen_task");
}
