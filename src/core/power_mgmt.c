// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "power_mgmt.h"
#include "datapoints.h"
#include "event_manager.h"
#include "debug.h"

#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "power"

/* DFS bounds: 160 MHz is the project's regular clock, 80 MHz the minimum
 * WiFi allows. APB stays at 80 MHz across this range, so LEDC (SSR-PWM) and
 * I2C timings are unaffected. Light sleep stays OFF on purpose: it would
 * kill the USB-Serial/JTAG console and risk WS timeouts. */
#define POWER_FREQ_MAX_MHZ 160
#define POWER_FREQ_MIN_MHZ 80

/* Module state. s_llLastActivityUs: esp_timer stamp of the last request/
 * activity (written from any task, read by the monitor tick). s_bLow: current
 * mode (HIGH=false). s_bInited: false if esp_pm setup failed -> every entry
 * point is a no-op and the device stays at full clock. s_hLock serialises
 * mode_apply between power_mgmt_activity_note (WS/OTA/local-server task
 * contexts) and power_mgmt_tick (main monitor task). */
static esp_pm_lock_handle_t s_hCpuMax;         /* held -> full clock (HIGH) */
static SemaphoreHandle_t    s_hLock;           /* protects mode transitions */
static volatile int64_t     s_llLastActivityUs;
static bool                 s_bLow    = false;
static bool                 s_bInited = false;
static power_mgmt_providers_t s_stProv;        /* injected by main (DI)     */

/* power_mgmt_providers_set — inject the probes/actuators (dependency inversion).
 *
 * Copies the struct; missing (NULL) providers default to the safe answer in
 * power_mgmt_tick (treated as "not idle" -> stays HIGH).
 * Called by: wire_core_hooks (src/main/main.c): pump_idle=glue_pump_idle,
 *            session_up=fountain_proto_running, radio_ps_low=glue_power_low,
 *            proto_slow=glue_proto_slow (both feed comm_adaptation_apply)
 * Related: s_stProv, mode_apply
 */
void power_mgmt_providers_set(const power_mgmt_providers_t *pstProviders)
{
    if (pstProviders) s_stProv = *pstProviders;
}

/* mode_apply — switch HIGH<->LOW: PM lock, modem sleep, protocol grid, DP, event.
 *
 * LOW: release the CPU_FREQ_MAX lock (DFS may drop to 80 MHz), ask main to
 * enable modem sleep and the 60-s protocol grid. HIGH: the reverse. Mirrors the
 * mode into System_Power_Mode, publishes EVT_POWER_MODE_CHANGED and logs.
 * Caller must hold s_hLock. Does not check for a no-op transition itself.
 * Called by: power_mgmt_activity_note, power_mgmt_tick
 * Calls: esp_pm_lock_release/acquire, s_stProv.radio_ps_low, s_stProv.proto_slow,
 *        event_manager_publish
 * Related: DP_REF(System_Power_Mode), EVT_POWER_MODE_CHANGED (-> logging bridge),
 *          comm_adaptation_apply in main.c (combines with the POOR-link signal)
 */
static void mode_apply(bool bLow)
{
    if (bLow) {
        esp_pm_lock_release(s_hCpuMax);              /* DFS may go to 80 MHz */
        if (s_stProv.radio_ps_low) s_stProv.radio_ps_low(true);   /* modem sleep */
        if (s_stProv.proto_slow)   s_stProv.proto_slow(true);     /* 60 s grid   */
    } else {
        esp_pm_lock_acquire(s_hCpuMax);              /* pin 160 MHz          */
        if (s_stProv.radio_ps_low) s_stProv.radio_ps_low(false);
        if (s_stProv.proto_slow)   s_stProv.proto_slow(false);
    }
    s_bLow = bLow;
    DP_REF(System_Power_Mode) = bLow ? 1 : 0;
    {
        uint8_t ucMode = bLow ? 1 : 0;
        event_manager_publish(EVT_POWER_MODE_CHANGED, &ucMode, sizeof(ucMode));
    }
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "mode -> %s", bLow ? "LOW" : "HIGH");
}

/* power_mgmt_init — configure DFS (80..160 MHz, no light sleep) and start in HIGH.
 *
 * Creates the CPU_FREQ_MAX lock and the mutex, acquires the lock (HIGH), stamps
 * the activity time. Any failure leaves s_bInited false: power management is
 * then inactive (device stays at the full clock) and all other functions
 * return immediately — deliberately non-fatal for the boot sequence.
 * Called by: main_init (src/main/main.c), after wire_core_hooks
 * Related: POWER_FREQ_MAX_MHZ/MIN_MHZ, DP_REF(System_Power_Mode)
 */
void power_mgmt_init(void)
{
    esp_pm_config_t stCfg = {
        .max_freq_mhz = POWER_FREQ_MAX_MHZ,
        .min_freq_mhz = POWER_FREQ_MIN_MHZ,
        .light_sleep_enable = false,
    };
    esp_err_t e = esp_pm_configure(&stCfg);
    if (e != ESP_OK) {
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "esp_pm_configure failed (%d) — power management inactive", (int)e);
        return;
    }
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "app_high", &s_hCpuMax) != ESP_OK)
        return;
    s_hLock = xSemaphoreCreateMutex();
    if (!s_hLock) return;

    esp_pm_lock_acquire(s_hCpuMax);                  /* start in HIGH */
    s_llLastActivityUs = esp_timer_get_time();
    DP_REF(System_Power_Mode) = 0;
    s_bInited = true;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
            "init: DFS %d..%d MHz, LOW after %us idle",
            POWER_FREQ_MIN_MHZ, POWER_FREQ_MAX_MHZ, (unsigned)POWER_IDLE_TO_LOW_S);
}

/* power_mgmt_activity_note — "something active happened": refresh the idle
 * window and leave LOW immediately.
 *
 * Lock-free fast path when already HIGH (just the timestamp); takes s_hLock
 * only for the LOW->HIGH transition. Thread-safe; called from the WS client
 * task (command/dp_write/named dp_read), the OTA task and the monitor tick.
 * Called by: task_com.c (cb_fill_snapshot, cb_on_command, cb_on_dp_write,
 *            cb_on_ready), ota_task.c, power_mgmt_tick (pump busy/session lost)
 * Calls: mode_apply(false)
 * Related: POWER_IDLE_TO_LOW_S, s_llLastActivityUs
 */
void power_mgmt_activity_note(void)
{
    if (!s_bInited) return;
    s_llLastActivityUs = esp_timer_get_time();
    if (!s_bLow) return;
    xSemaphoreTake(s_hLock, portMAX_DELAY);
    if (s_bLow) mode_apply(false);
    xSemaphoreGive(s_hLock);
}

/* power_mgmt_tick — periodic mode evaluation (every 5 s from the monitor cycle).
 *
 * In LOW: if the pump became busy or the session dropped, go HIGH at once (via
 * power_mgmt_activity_note). In HIGH: enter LOW once pump idle AND session up
 * AND no activity for POWER_IDLE_TO_LOW_S. Missing providers count as "not
 * idle"/"no session", i.e. the device never leaves HIGH.
 * Called by: main_monitor_cycle (src/main/main.c, TM_TASK_MONITOR)
 * Calls: s_stProv.pump_idle (pump_idle_get), s_stProv.session_up
 *        (fountain_proto_running), mode_apply(true)
 * Related: power_mgmt_activity_note, DP_REF(System_Power_Mode)
 */
void power_mgmt_tick(void)
{
    if (!s_bInited) return;

    /* "No active task": pump resting AND the server session is up (a pending
     * (re)connect wants the full clock for the TLS handshake). Probes are
     * injected by main; missing probes default to the safe answer (HIGH). */
    bool bPumpIdle = s_stProv.pump_idle  ? s_stProv.pump_idle()  : false;
    bool bSession  = s_stProv.session_up ? s_stProv.session_up() : false;

    if (s_bLow) {
        if (!bPumpIdle || !bSession) power_mgmt_activity_note();  /* -> HIGH */
        return;
    }

    int64_t llIdleUs = esp_timer_get_time() - s_llLastActivityUs;
    if (bPumpIdle && bSession && llIdleUs >= (int64_t)POWER_IDLE_TO_LOW_S * 1000000LL) {
        xSemaphoreTake(s_hLock, portMAX_DELAY);
        if (!s_bLow) mode_apply(true);
        xSemaphoreGive(s_hLock);
    }
}

