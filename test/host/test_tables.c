// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of the two project tables in src/main: task_table.c (periodic
 * tasks under the task manager) and watchdog_table.c (supervision channels).
 * Checks the registered definitions (ids, periods, priorities, cores, stack),
 * that a watchdog heartbeat is reported only after a SUCCESSFUL cycle and on
 * the right channel, the channel deadlines/escalation settings (the pump
 * channel reboots, the CAN channel never does) and the glue functions.
 */
#include <string.h>
#include "tcheck.h"
#include "task_table.h"
#include "watchdog_table.h"
#include "task_measure.h"
#include "pump_task.h"
#include "canopen_task.h"
#include "system.h"

int g_mock_crit_depth;

/* ---- task manager / watchdog recorders -------------------------------------- */
static struct {
    tm_periodic_task_def_t astDef[TASK_MANAGER_MAX_TASKS]; bool abReg[TASK_MANAGER_MAX_TASKS];
    int slRegs; int slRegFailAt;
    wd_channel_def_t astCh[16]; bool abCh[16]; int slChRegs; int slChFailAt;
    bool (*pfnReboot)(uint32_t);
    int aslBeats[16]; int slBeatTotal;
    esp_err_t aeCycleRet[4]; int aslCycleCalls[4];
    int slRebootCalls; uint32_t ulRebootMs; bool bRebootRet;
    int slProtoRecover, slCanRecover; bool bLinkUp, bProtoRet, bCanRet;
} m = { .slRegFailAt = -1, .slChFailAt = -1 };

esp_err_t tm_register_periodic(tm_task_id_t id, const tm_periodic_task_def_t *d)
{
    if ((int)id == m.slRegFailAt) return ESP_FAIL;
    if (id >= TASK_MANAGER_MAX_TASKS) return ESP_ERR_INVALID_ARG;
    m.astDef[id] = *d; m.abReg[id] = true; m.slRegs++;
    return ESP_OK;
}
void wd_reboot_hook_set(bool (*pfn)(uint32_t)) { m.pfnReboot = pfn; }
esp_err_t wd_register(uint32_t id, const wd_channel_def_t *d)
{
    if ((int)id == m.slChFailAt) return ESP_FAIL;
    if (id >= 16) return ESP_ERR_INVALID_ARG;
    m.astCh[id] = *d; m.abCh[id] = true; m.slChRegs++;
    return ESP_OK;
}
void wd_heartbeat(uint32_t id) { if (id < 16) m.aslBeats[id]++; m.slBeatTotal++; }

/* ---- the module cycle functions the wrappers call ---------------------------- */
esp_err_t measure_task_start(tm_task_ctx_t *c) { (void)c; return ESP_OK; }
esp_err_t measure_task_stop(tm_task_ctx_t *c)  { (void)c; return ESP_OK; }
esp_err_t measure_task_cycle(tm_task_ctx_t *c) { (void)c; m.aslCycleCalls[TM_TASK_MEASURE]++; return m.aeCycleRet[TM_TASK_MEASURE]; }
esp_err_t main_monitor_cycle(tm_task_ctx_t *c) { (void)c; m.aslCycleCalls[TM_TASK_MONITOR]++; return m.aeCycleRet[TM_TASK_MONITOR]; }
esp_err_t pump_task_cycle(tm_task_ctx_t *c)    { (void)c; m.aslCycleCalls[TM_TASK_PUMP]++;    return m.aeCycleRet[TM_TASK_PUMP]; }
esp_err_t canopen_task_cycle(tm_task_ctx_t *c) { (void)c; m.aslCycleCalls[TM_TASK_CANOPEN]++; return m.aeCycleRet[TM_TASK_CANOPEN]; }

/* ---- what the watchdog glue reaches ------------------------------------------ */
bool system_reboot_deferred(uint32_t ms) { m.slRebootCalls++; m.ulRebootMs = ms; return m.bRebootRet; }
bool fountain_proto_recover(void) { m.slProtoRecover++; return m.bProtoRet; }
bool wlan_com_connected_get(void) { return m.bLinkUp; }
bool canopen_recover(void) { m.slCanRecover++; return m.bCanRet; }

static const int k_aslChannelOfTask[TM_TASK_COUNT] = {
    [TM_TASK_MEASURE] = WD_CH_MEASURE, [TM_TASK_MONITOR] = WD_CH_MONITOR,
    [TM_TASK_PUMP] = WD_CH_PUMP, [TM_TASK_CANOPEN] = WD_CH_CANOPEN,
};

static void test_task_table(void)
{
    TCHECK(task_table_register_all() == ESP_OK && m.slRegs == TM_TASK_COUNT, "all %d tasks registered", (int)TM_TASK_COUNT);
    bool bAll = true;
    for (int i = 0; i < TM_TASK_COUNT; i++)
        bAll = bAll && m.abReg[i] && m.astDef[i].name && m.astDef[i].on_cycle && m.astDef[i].stack_size >= 4096 &&
               m.astDef[i].twdt_subscribe && m.astDef[i].max_runtime_ms > 0;
    TCHECK(bAll, "every task: name, cycle callback, >= 4 kB stack, TWDT, runtime budget");
    TCHECK(TM_TASK_COUNT <= TASK_MANAGER_MAX_TASKS, "table fits the task manager");

    const tm_periodic_task_def_t *p = &m.astDef[TM_TASK_PUMP];
    TCHECK(p->period_ms == PUMP_TASK_PERIOD_MS && p->period_ms == 200 && p->max_runtime_ms < p->period_ms,
           "pump: 200 ms period, budget below the period");
    bool bHighest = true;
    for (int i = 0; i < TM_TASK_COUNT; i++) if (i != TM_TASK_PUMP) bHighest = bHighest && m.astDef[i].priority < p->priority;
    TCHECK(bHighest && p->core_id == 1, "pump: highest priority of the table, core 1");
    TCHECK(m.astDef[TM_TASK_CANOPEN].core_id == 0 && m.astDef[TM_TASK_MONITOR].core_id == 0,
           "CANopen and monitor stay off the control core");
    TCHECK(m.astDef[TM_TASK_CANOPEN].period_ms == CANOPEN_TASK_PERIOD_MS && m.astDef[TM_TASK_MEASURE].period_ms == 5000 &&
           m.astDef[TM_TASK_MONITOR].period_ms == 5000, "periods: CANopen 10 ms, measure/monitor 5 s");
    TCHECK(m.astDef[TM_TASK_MEASURE].on_start == measure_task_start && m.astDef[TM_TASK_MEASURE].on_stop == measure_task_stop &&
           !m.astDef[TM_TASK_PUMP].on_start, "measure has start/stop hooks, pump none");

    /* heartbeat only after a successful cycle, on the task's own channel */
    for (int i = 0; i < TM_TASK_COUNT; i++) {
        int ch = k_aslChannelOfTask[i];
        int b0 = m.aslBeats[ch], t0 = m.slBeatTotal, c0 = m.aslCycleCalls[i];
        m.aeCycleRet[i] = ESP_OK;
        esp_err_t e1 = m.astDef[i].on_cycle(NULL);
        bool bOk = e1 == ESP_OK && m.aslCycleCalls[i] == c0 + 1 && m.aslBeats[ch] == b0 + 1 && m.slBeatTotal == t0 + 1;
        m.aeCycleRet[i] = ESP_FAIL;
        esp_err_t e2 = m.astDef[i].on_cycle(NULL);
        bOk = bOk && e2 == ESP_FAIL && m.aslCycleCalls[i] == c0 + 2 && m.slBeatTotal == t0 + 1;
        TCHECK(bOk, "%s: heartbeat on channel %d after ESP_OK only, error passed through", m.astDef[i].name, ch);
    }

    m.slRegFailAt = TM_TASK_PUMP; m.slRegs = 0;
    TCHECK(task_table_register_all() == ESP_FAIL && m.slRegs == TM_TASK_PUMP, "registration stops at the first error");
    m.slRegFailAt = -1;
}

static void test_watchdog_table(void)
{
    TCHECK(watchdog_table_register_all() == ESP_OK && m.slChRegs == WD_CH_COUNT, "all %d channels registered", (int)WD_CH_COUNT);
    bool bAll = true;
    for (int i = 0; i < WD_CH_COUNT; i++) bAll = bAll && m.abCh[i] && m.astCh[i].name && m.astCh[i].deadline_ms > 0;
    TCHECK(bAll, "every channel id has a named definition with a deadline");

    /* deadlines must exceed the heartbeat period of their source with margin */
    TCHECK(m.astCh[WD_CH_PUMP].deadline_ms == 2000 && m.astCh[WD_CH_PUMP].deadline_ms >= 5 * PUMP_TASK_PERIOD_MS,
           "pump: 2-s deadline (>= 5 cycles)");
    TCHECK(m.astCh[WD_CH_PUMP].escalate_reboot && m.astCh[WD_CH_PUMP].max_soft == 1 && !m.astCh[WD_CH_PUMP].recover &&
           !m.astCh[WD_CH_PUMP].reboot_allowed, "pump: one grace period, then an unconditional reboot");
    TCHECK(m.astCh[WD_CH_MEASURE].deadline_ms >= 2 * 5000 + 2000 && m.astCh[WD_CH_MONITOR].deadline_ms >= 2 * 5000 + 1000,
           "measure/monitor: deadline covers two 5-s periods plus the cycle budget");
    TCHECK(m.astCh[WD_CH_EVENT].deadline_ms >= 3 * 5000 && m.astCh[WD_CH_EVENT].escalate_reboot, "event: 30 s, reboots");
    TCHECK(!m.astCh[WD_CH_CANOPEN].escalate_reboot && m.astCh[WD_CH_CANOPEN].recover && m.astCh[WD_CH_CANOPEN].max_soft == 255,
           "CANopen: driver restart only, never a reboot");
    TCHECK(m.astCh[WD_CH_SESSION].deadline_ms == 180000 && m.astCh[WD_CH_SESSION].max_soft == 5 &&
           m.astCh[WD_CH_SESSION].recover && m.astCh[WD_CH_SESSION].reboot_allowed && m.astCh[WD_CH_SESSION].escalate_reboot,
           "session: 180 s, 5 restarts, reboot gated by the link");

    /* glue */
    TCHECK(m.pfnReboot != NULL, "reboot hook injected");
    m.bRebootRet = true;
    TCHECK(m.pfnReboot(2000) && m.slRebootCalls == 1 && m.ulRebootMs == 2000, "reboot hook -> deferred core reboot path");
    m.bRebootRet = false;
    TCHECK(!m.pfnReboot(1), "reboot refusal passed back to the watchdog");

    m.bProtoRet = true;
    TCHECK(m.astCh[WD_CH_SESSION].recover(NULL) && m.slProtoRecover == 1, "session recovery restarts the protocol client");
    m.bProtoRet = false;
    TCHECK(!m.astCh[WD_CH_SESSION].recover(NULL), "failed recovery reported");
    m.bLinkUp = false;
    TCHECK(!m.astCh[WD_CH_SESSION].reboot_allowed(NULL), "no WLAN link: session reboot not allowed");
    m.bLinkUp = true;
    TCHECK(m.astCh[WD_CH_SESSION].reboot_allowed(NULL), "WLAN link up: session reboot allowed");
    m.bCanRet = true;
    TCHECK(m.astCh[WD_CH_CANOPEN].recover(NULL) && m.slCanRecover == 1, "CAN recovery restarts the driver");

    m.slChFailAt = WD_CH_EVENT; m.slChRegs = 0;
    TCHECK(watchdog_table_register_all() == ESP_FAIL && m.slChRegs == WD_CH_EVENT, "registration stops at the first error");
}

int main(void)
{
    test_task_table();
    test_watchdog_table();
    return tcheck_summary("tables");
}
