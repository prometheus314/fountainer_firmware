// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/core/power_mgmt.c (two-state power model) with the real
 * datapoint store: inert behaviour when the PM setup fails, HIGH -> LOW only
 * after 300 s without activity while the pump rests and the session is up,
 * immediate return to HIGH on activity / busy pump / lost session, balanced
 * use of the CPU-frequency lock, the System_Power_Mode datapoint, the
 * EVT_POWER_MODE_CHANGED event and the provider callbacks.
 */
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "power_mgmt.h"
#include "datapoints.h"
#include "event_manager.h"
#include "debug.h"
#include "esp_pm.h"
#include "esp_timer.h"

int     g_mock_crit_depth;
int64_t g_mock_time_us = 1000000;

static struct {
    esp_err_t eCfgRet, eCreateRet;
    int slCfg, slCreate, slAcq, slRel;
    int slMinMhz, slMaxMhz; bool bLightSleep;
    bool bPumpIdle, bSession;
    int slPsCalls, slSlowCalls; bool bPsLow, bSlow;
    int slEvents; uint8_t ucEvMode;
} m;

esp_err_t esp_pm_configure(const void *pv)
{
    const esp_pm_config_t *c = pv;
    m.slCfg++; m.slMinMhz = c->min_freq_mhz; m.slMaxMhz = c->max_freq_mhz; m.bLightSleep = c->light_sleep_enable;
    return m.eCfgRet;
}
esp_err_t esp_pm_lock_create(esp_pm_lock_type_t t, int a, const char *n, esp_pm_lock_handle_t *h)
{
    (void)a; (void)n;
    m.slCreate++;
    if (m.eCreateRet != ESP_OK || t != ESP_PM_CPU_FREQ_MAX) return ESP_FAIL;
    *h = (esp_pm_lock_handle_t)&m;
    return ESP_OK;
}
esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t h) { (void)h; m.slAcq++; return ESP_OK; }
esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t h) { (void)h; m.slRel++; return ESP_OK; }
esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t h)  { (void)h; return ESP_OK; }

esp_err_t event_manager_publish(system_event_t ev, const void *data, size_t len)
{
    if (ev == EVT_POWER_MODE_CHANGED && data && len == 1) { m.slEvents++; m.ucEvMode = *(const uint8_t *)data; }
    return ESP_OK;
}
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{ (void)t; (void)l; (void)tag; (void)file; (void)line; (void)fmt; }

static bool prov_pump_idle(void)  { return m.bPumpIdle; }
static bool prov_session(void)    { return m.bSession; }
static void prov_ps(bool b)       { m.slPsCalls++; m.bPsLow = b; }
static void prov_slow(bool b)     { m.slSlowCalls++; m.bSlow = b; }

static void advance_s(int s) { g_mock_time_us += (int64_t)s * 1000000; }
#define HELD() (m.slAcq - m.slRel)       /* 1 = CPU pinned at full clock */

int main(void)
{
    dp_init(NULL);

    /* ---- inert when the PM setup fails ---------------------------------- */
    m.eCfgRet = ESP_FAIL;
    power_mgmt_init();
    m.bPumpIdle = m.bSession = true;
    advance_s(1000);
    power_mgmt_tick();
    power_mgmt_activity_note();
    TCHECK(m.slCfg == 1 && m.slCreate == 0 && m.slAcq == 0 && m.slEvents == 0,
           "esp_pm_configure fails: module inert (no lock, no mode change)");

    m.eCfgRet = ESP_OK; m.eCreateRet = ESP_FAIL;
    power_mgmt_init();
    advance_s(1000);
    power_mgmt_tick();
    TCHECK(m.slCreate == 1 && m.slAcq == 0 && m.slEvents == 0, "lock creation fails: module inert");

    /* ---- regular init ---------------------------------------------------- */
    m.eCreateRet = ESP_OK;
    power_mgmt_init();
    TCHECK(m.slMinMhz == 80 && m.slMaxMhz == 160 && !m.bLightSleep, "DFS 80..160 MHz, light sleep off");
    TCHECK(HELD() == 1 && DP_REF(System_Power_Mode) == 0, "starts in HIGH with the lock held");

    /* providers missing: never LOW */
    advance_s(POWER_IDLE_TO_LOW_S + 10);
    power_mgmt_tick();
    TCHECK(HELD() == 1 && m.slEvents == 0, "no providers: stays HIGH after the idle time");

    power_mgmt_providers_set(NULL);            /* NULL is ignored */
    const power_mgmt_providers_t stProv = { prov_pump_idle, prov_session, prov_ps, prov_slow };
    power_mgmt_providers_set(&stProv);

    /* ---- conditions for LOW ---------------------------------------------- */
    power_mgmt_activity_note();                /* restart the idle window */
    m.bPumpIdle = true; m.bSession = true;
    advance_s(POWER_IDLE_TO_LOW_S - 1);
    power_mgmt_tick();
    TCHECK(HELD() == 1 && DP_REF(System_Power_Mode) == 0, "299 s idle: still HIGH");
    advance_s(1);
    m.bPumpIdle = false;
    power_mgmt_tick();
    TCHECK(HELD() == 1, "300 s idle but pump busy: HIGH");
    m.bPumpIdle = true; m.bSession = false;
    power_mgmt_tick();
    TCHECK(HELD() == 1, "300 s idle but no session: HIGH");
    m.bSession = true;
    power_mgmt_tick();
    TCHECK(HELD() == 0 && DP_REF(System_Power_Mode) == 1, "300 s idle, pump idle, session up: LOW, lock released");
    TCHECK(m.slEvents == 1 && m.ucEvMode == 1, "EVT_POWER_MODE_CHANGED(1)");
    TCHECK(m.slPsCalls == 1 && m.bPsLow && m.slSlowCalls == 1 && m.bSlow, "providers: modem sleep on, slow grid on");

    power_mgmt_tick();
    TCHECK(HELD() == 0 && m.slEvents == 1 && m.slPsCalls == 1, "LOW is stable: no repeated transition");

    /* ---- back to HIGH ---------------------------------------------------- */
    power_mgmt_activity_note();
    TCHECK(HELD() == 1 && DP_REF(System_Power_Mode) == 0 && m.slEvents == 2 && m.ucEvMode == 0,
           "activity: HIGH at once, lock re-acquired, event(0)");
    TCHECK(m.slPsCalls == 2 && !m.bPsLow && m.slSlowCalls == 2 && !m.bSlow, "providers switched back");
    power_mgmt_activity_note();
    TCHECK(HELD() == 1 && m.slEvents == 2, "activity in HIGH: no transition, lock not acquired twice");

    /* the activity restarted the 300-s window */
    advance_s(POWER_IDLE_TO_LOW_S - 1);
    power_mgmt_tick();
    TCHECK(HELD() == 1, "window restarted by the activity: 299 s later still HIGH");
    advance_s(1);
    power_mgmt_tick();
    TCHECK(HELD() == 0, "LOW again after a full idle window");

    m.bPumpIdle = false;
    power_mgmt_tick();
    TCHECK(HELD() == 1 && DP_REF(System_Power_Mode) == 0, "pump leaves idle while LOW: HIGH on the next tick");

    m.bPumpIdle = true;
    advance_s(POWER_IDLE_TO_LOW_S);
    power_mgmt_tick();
    TCHECK(HELD() == 0, "LOW again");
    m.bSession = false;
    power_mgmt_tick();
    TCHECK(HELD() == 1, "session lost while LOW: HIGH on the next tick");
    advance_s(POWER_IDLE_TO_LOW_S + 5);
    power_mgmt_tick();
    TCHECK(HELD() == 1, "no session: stays HIGH however long it idles");

    TCHECK(m.slAcq - m.slRel == 1 && m.slEvents == 6, "lock balanced over all transitions (%d events)", m.slEvents);
    return tcheck_summary("power_mgmt");
}
