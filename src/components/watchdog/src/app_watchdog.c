// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "app_watchdog.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "event_manager.h"
#include "logging.h"

/* app_watchdog.c — channel-based progress watchdog with staged recovery.
 *
 * Model: every channel (src/main/watchdog_table.c: session, measure, monitor,
 * event, pump, canopen) has a deadline; producers call wd_heartbeat(id) only
 * after real work. The "app_wd" task (prio 6, core 0, every 2 s) runs
 * check_channel for each channel: when the deadline is exceeded it executes ONE
 * stage per silent period — up to max_soft soft recoveries (injected `recover`,
 * e.g. WS-client restart / TWAI driver restart), then escalate() to a device
 * reboot through the injected hook (system_reboot_deferred), gated by the
 * channel's `reboot_allowed` probe and by the RTC reboot-loop brake
 * (WD_REBOOT_BRAKE_MAX = 3 watchdog reboots without a session success).
 * The reboot reason survives in RTC_NOINIT memory and is served to main as the
 * boot diagnosis (wd_boot_diag_get -> DP System_WD_Last_*, EVT_WD_BOOT_DIAGNOSIS).
 * Locking: s_xBeatLock (spinlock) around the per-channel beat state only.
 */
static const char *TAG = "app_wd";

/* Reboot reason across a software reset (NOT across power-on). */
#define WD_RTC_MAGIC 0x57444F47u   /* "WDOG" */
typedef struct {
    uint32_t ulMagic;              /* WD_RTC_MAGIC = contents valid           */
    uint8_t  ucPending;            /* 1 = next boot is a watchdog reboot     */
    uint8_t  ucChannel;            /* channel that escalated                  */
    uint16_t usCheckpoint;         /* its last wd_checkpoint value            */
    uint8_t  ucSoftCount;          /* soft recoveries tried before the reboot */
    uint8_t  ucRebootsWithoutSuccess;  /* brake counter (reset by session ok) */
    uint32_t ulUptimeS;            /* uptime at escalation                    */
} wd_rtc_t;
RTC_NOINIT_ATTR static wd_rtc_t s_stRtc;   /* survives esp_restart, not power-on */

/* Runtime state of one supervision channel. */
typedef struct {
    bool bUsed;                    /* registered                             */
    wd_channel_def_t stDef;        /* copy of the project definition         */
    int64_t  llLastBeatUs;         /* last heartbeat / last stage (re-armed) */
    uint16_t usCheckpoint;         /* position marker for the diagnosis      */
    uint8_t  ucSoftCount;          /* soft recoveries since the last beat    */
    bool     bInTimeout;           /* deadline currently exceeded            */
    bool     bBrakeLogged;         /* brake message emitted once             */
} wd_channel_t;

static wd_channel_t  s_astCh[WD_MAX_CHANNELS];      /* indexed by channel id      */
static wd_boot_diag_t s_stDiag;                     /* diagnosis of the last boot */
static bool (*s_pfnReboot)(uint32_t ulDelayMs);     /* injected reboot hook       */
static TaskHandle_t  s_hTask;                       /* "app_wd" check task        */

/* Heartbeats arrive from arbitrary tasks while the check task reads them —
 * the 64-bit timestamp is NOT atomic on Xtensa (torn read = false or
 * missed timeout). Short critical section around beat state only; actions
 * (log/publish/recover/reboot) always run OUTSIDE it. */
static portMUX_TYPE s_xBeatLock = portMUX_INITIALIZER_UNLOCKED;

/* publish_wd_event — publish an EVT_WD_* with evt_task_info_t {channel, info}.
 *
 * Called by: wd_heartbeat, check_channel, escalate
 * Calls: event_manager_publish
 */
static void publish_wd_event(system_event_t eEvent, uint32_t ulId, int slInfo)
{
    evt_task_info_t stInfo = { .ucTaskId = (unsigned char)ulId, .slReason = slInfo };
    event_manager_publish(eEvent, &stInfo, sizeof(stInfo));
}

/* wd_init — reset runtime tables and read/initialise the RTC reboot record.
 *
 * Bad magic (power-on, brown-out, first boot after flashing) -> record cleared,
 * brake released. Valid magic with ucPending -> the previous run ended in a
 * watchdog reboot: copy the record into s_stDiag (bValid = true) and clear
 * ucPending so a later non-watchdog reset is not misreported. Must run before any
 * wd_register and before main reads wd_boot_diag_get. Always ESP_OK.
 * Called by: main_init (main.c), right after logging_init_early
 * Related: escalate (writes the record), wd_boot_diag_get
 */
esp_err_t wd_init(void)
{
    memset(s_astCh, 0, sizeof(s_astCh));
    memset(&s_stDiag, 0, sizeof(s_stDiag));

    if (s_stRtc.ulMagic != WD_RTC_MAGIC) {
        /* Power-on / brown-out: RTC content is garbage -> fresh start,
         * which also releases the reboot brake. */
        memset(&s_stRtc, 0, sizeof(s_stRtc));
        s_stRtc.ulMagic = WD_RTC_MAGIC;
        return ESP_OK;
    }
    /* The brake counter survives ANY soft reset (commanded reboot, OTA,
     * panic) — report it regardless of whether THIS reset was a WD reboot, so
     * System_WD_Reboot_Count reflects the armed brake (fixed 2026-11-04). */
    s_stDiag.ucRebootsWithoutSuccess = s_stRtc.ucRebootsWithoutSuccess;
    if (s_stRtc.ucPending) {
        s_stDiag.bValid       = true;
        s_stDiag.ucChannel    = s_stRtc.ucChannel;
        s_stDiag.usCheckpoint = s_stRtc.usCheckpoint;
        s_stDiag.ucSoftCount  = s_stRtc.ucSoftCount;
        s_stDiag.ulUptimeS    = s_stRtc.ulUptimeS;
        s_stRtc.ucPending = 0;
    }
    return ESP_OK;
}

/* wd_reboot_hook_set — inject the reboot action used by escalate().
 *
 * The hook must schedule a reboot and return true; false means "refused" (the
 * watchdog then clears the pending RTC flag and keeps soft-recovering).
 * Called by: watchdog_table_register_all (main/watchdog_table.c) ->
 *            wd_glue_reboot -> system_reboot_deferred (core/system.c)
 */
void wd_reboot_hook_set(bool (*pfnReboot)(uint32_t ulDelayMs))
{
    s_pfnReboot = pfnReboot;
}

/* wd_register — install a channel definition (copied) and arm its deadline now.
 *
 * Requires id < WD_MAX_CHANNELS, a name and deadline_ms > 0; a channel may be
 * registered once. The first deadline counts from registration, i.e. from boot —
 * producers that need longer to start (e.g. the session: WLAN + TLS) get their
 * first heartbeat from main's EVT_SESSION_READY glue or rely on deadline_ms (180 s)
 * being long enough; the 15-s channels start ticking immediately after tm_start_all.
 * Called by: watchdog_table_register_all (main/watchdog_table.c)
 */
esp_err_t wd_register(uint32_t ulId, const wd_channel_def_t *pstDef)
{
    if (ulId >= WD_MAX_CHANNELS || !pstDef || !pstDef->name ||
        pstDef->deadline_ms == 0)
        return ESP_ERR_INVALID_ARG;
    if (s_astCh[ulId].bUsed) return ESP_ERR_INVALID_STATE;

    s_astCh[ulId].bUsed = true;
    s_astCh[ulId].stDef = *pstDef;
    s_astCh[ulId].llLastBeatUs = esp_timer_get_time();
    return ESP_OK;
}

/* wd_heartbeat — report completed work on a channel (re-arms the deadline).
 *
 * Under the beat spinlock: timestamp = now, soft counter/timeout/brake-logged
 * flags cleared. If the channel was in timeout, "recovered" is logged and
 * EVT_WD_RECOVERY_SUCCESS + LOG_EVT_WD_RECOVERED are emitted OUTSIDE the lock.
 * Safe from any task (not from ISR: logging/event publish). Unknown/unregistered
 * ids are ignored.
 * Called by: task_table.c cycle wrappers (WD_CH_MEASURE/MONITOR/PUMP/CANOPEN after
 *            an ESP_OK cycle), main.c glue (WD_CH_SESSION via task_com on_alive and
 *            EVT_SESSION_READY, WD_CH_EVENT via the EVT_MONITOR_TICK subscriber)
 * Related: check_channel (consumer of llLastBeatUs)
 */
void wd_heartbeat(uint32_t ulId)
{
    if (ulId >= WD_MAX_CHANNELS || !s_astCh[ulId].bUsed) return;
    wd_channel_t *pstCh = &s_astCh[ulId];

    bool bWasInTimeout;
    uint8_t ucSoft;
    portENTER_CRITICAL(&s_xBeatLock);
    bWasInTimeout = pstCh->bInTimeout;
    ucSoft        = pstCh->ucSoftCount;
    pstCh->llLastBeatUs = esp_timer_get_time();
    pstCh->ucSoftCount  = 0;
    pstCh->bInTimeout   = false;
    pstCh->bBrakeLogged = false;
    portEXIT_CRITICAL(&s_xBeatLock);

    if (bWasInTimeout) {
        ESP_LOGI(TAG, "channel '%s' recovered", pstCh->stDef.name);
        publish_wd_event(EVT_WD_RECOVERY_SUCCESS, ulId, ucSoft);
        LOG_EMIT2(LOG_LEVEL_INFO, LOG_MOD_SYSTEM, LOG_EVT_WD_RECOVERED,
                  ulId, ucSoft, pstCh->stDef.name);
    }
}

/* wd_checkpoint — store a position marker that is persisted with a WD reboot.
 *
 * Plain 16-bit store (atomic). Currently no producer in the firmware sets
 * checkpoints, so the diagnosis reports 0.
 * Related: escalate (copies it into RTC), DP System_WD_Last_Checkpoint
 */
void wd_checkpoint(uint32_t ulId, uint16_t usCheckpoint)
{
    if (ulId >= WD_MAX_CHANNELS || !s_astCh[ulId].bUsed) return;
    s_astCh[ulId].usCheckpoint = usCheckpoint;
}

/* wd_session_success_note — application-level success: release the reboot brake.
 *
 * Zeroes the RTC counter of watchdog reboots without success (logged if it was
 * non-zero). Runs in the event_mgr task.
 * Called by: glue_wd_session_success (main.c) on EVT_SESSION_READY
 * Related: escalate (brake check), WD_REBOOT_BRAKE_MAX
 */
void wd_session_success_note(void)
{
    if (s_stRtc.ucRebootsWithoutSuccess)
        ESP_LOGI(TAG, "session success — reboot brake reset (was %u)",
                 (unsigned)s_stRtc.ucRebootsWithoutSuccess);
    s_stRtc.ucRebootsWithoutSuccess = 0;
}

/* wd_boot_diag_get — copy the previous run's watchdog-reboot diagnosis.
 *
 * Returns bValid: true only if the last reset was escalated by this watchdog.
 * Note ucRebootsWithoutSuccess is copied only in that case; main reads it
 * unconditionally (0 after a non-WD reset). Available after wd_init.
 * Called by: main_init (main.c) -> DP System_WD_Last_Channel/_Checkpoint/
 *            System_WD_Reboot_Count, LOG_EVT_WD_BOOT_DIAG, EVT_WD_BOOT_DIAGNOSIS
 */
bool wd_boot_diag_get(wd_boot_diag_t *pstOut)
{
    if (pstOut) *pstOut = s_stDiag;
    return s_stDiag.bValid;
}

/* escalate — stage 2: persist the reason in RTC and reboot via the injected hook.
 *
 * Escalation: persist the reason in RTC, then reboot via the injected hook.
 * Gated by the channel's probe AND the reboot-loop brake. Order of gates:
 * (1) reboot_allowed probe (e.g. WLAN link down -> return, stay in soft recovery),
 * (2) brake: ucRebootsWithoutSuccess >= WD_REBOOT_BRAKE_MAX -> log once per
 * timeout episode (bBrakeLogged), EVT_WD_RECOVERY_FAILED, return, (3) no hook ->
 * error. Otherwise fill s_stRtc (pending, channel, checkpoint, soft count, uptime,
 * counter++), log LOG_EVT_WD_REBOOT, publish EVT_WD_REBOOT_REQUESTED and call the
 * hook with a 2-s delay; a refused hook clears ucPending again. Runs in the app_wd
 * task, outside the beat lock.
 * Called by: check_channel (after max_soft soft stages on an escalate_reboot channel)
 * Calls: wd_channel_def_t.reboot_allowed, s_pfnReboot (system_reboot_deferred),
 *        publish_wd_event, LOG_EMIT2
 * Related: wd_init (consumes the RTC record), wd_session_success_note (brake reset)
 */
static void escalate(uint32_t ulId, wd_channel_t *pstCh)
{
    if (pstCh->stDef.reboot_allowed &&
        !pstCh->stDef.reboot_allowed(pstCh->stDef.arg)) {
        /* e.g. no physical link: a reboot cannot help; the lower layers
         * keep retrying — stay in soft recovery. */
        return;
    }
    if (s_stRtc.ucRebootsWithoutSuccess >= WD_REBOOT_BRAKE_MAX) {
        if (!pstCh->bBrakeLogged) {
            ESP_LOGE(TAG, "channel '%s': reboot brake active (%u WD reboots "
                     "without success) — no further reboots until power cycle",
                     pstCh->stDef.name, (unsigned)s_stRtc.ucRebootsWithoutSuccess);
            LOG_EMIT2(LOG_LEVEL_ERROR, LOG_MOD_SYSTEM, LOG_EVT_WD_BRAKE,
                      ulId, s_stRtc.ucRebootsWithoutSuccess, pstCh->stDef.name);
            publish_wd_event(EVT_WD_RECOVERY_FAILED, ulId,
                             s_stRtc.ucRebootsWithoutSuccess);
            pstCh->bBrakeLogged = true;
        }
        return;
    }
    if (!s_pfnReboot) {
        ESP_LOGE(TAG, "no reboot hook injected — cannot escalate");
        return;
    }

    s_stRtc.ucPending     = 1;
    s_stRtc.ucChannel     = (uint8_t)ulId;
    s_stRtc.usCheckpoint  = pstCh->usCheckpoint;
    s_stRtc.ucSoftCount   = pstCh->ucSoftCount;
    s_stRtc.ulUptimeS     = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    s_stRtc.ucRebootsWithoutSuccess++;

    ESP_LOGE(TAG, "channel '%s': %u soft recoveries exhausted — rebooting "
             "(WD reboot %u/%u)", pstCh->stDef.name, (unsigned)pstCh->ucSoftCount,
             (unsigned)s_stRtc.ucRebootsWithoutSuccess, WD_REBOOT_BRAKE_MAX);
    LOG_EMIT2(LOG_LEVEL_ERROR, LOG_MOD_SYSTEM, LOG_EVT_WD_REBOOT,
              ulId, pstCh->usCheckpoint, pstCh->stDef.name);
    publish_wd_event(EVT_WD_REBOOT_REQUESTED, ulId, pstCh->usCheckpoint);

    if (!s_pfnReboot(2000))            /* 2 s: let log_read/events drain */
        s_stRtc.ucPending = 0;         /* hook refused -> keep running   */
}

/* check_channel — evaluate one channel's deadline and run at most one stage.
 *
 * elapsed < deadline -> nothing. Otherwise (under the beat lock) mark bInTimeout
 * and choose the stage: soft stage while ucSoftCount < max_soft (counter++), else
 * escalation if escalate_reboot, else warn-only (nothing but the re-arm). Every
 * branch re-arms llLastBeatUs = now, so stages are spaced by the full deadline
 * (e.g. session: WS restart every 180 s, reboot after the 6th silent period).
 * Actions outside the lock: soft stage logs LOG_EVT_WD_TIMEOUT, publishes
 * EVT_WD_TIMEOUT (+ EVT_WD_RECOVERY_STARTED and the injected recover() if any);
 * escalation calls escalate() and, if that did not reboot (probe/brake), runs
 * recover() again so the channel keeps trying. Runs in the app_wd task.
 * Called by: wd_task (every WD_CHECK_PERIOD_MS = 2 s per registered channel)
 * Calls: escalate, wd_channel_def_t.recover (fountain_proto_recover, canopen_recover)
 * Related: wd_heartbeat (clears bInTimeout/ucSoftCount)
 */
static void check_channel(uint32_t ulId, wd_channel_t *pstCh, int64_t llNowUs)
{
    /* Decide + re-arm under the beat lock; ACT outside of it (logging,
     * events, recover and reboot calls may block). */
    bool bSoftStage = false;
    bool bEscalate  = false;
    uint32_t ulElapsedMs;
    uint8_t  ucSoft;

    portENTER_CRITICAL(&s_xBeatLock);
    /* llNowUs is sampled once per scan in wd_task. A heartbeat that arrives
     * after that sample (other core, or while an earlier channel's recover()
     * blocked) is NEWER than "now": the difference is negative and used to
     * wrap to ~4.29e9 ms through the unsigned cast, i.e. a false timeout on
     * a channel that had just reported progress. Negative means "fresh". */
    int64_t llElapsedUs = llNowUs - pstCh->llLastBeatUs;
    if (llElapsedUs < 0) llElapsedUs = 0;
    ulElapsedMs = (uint32_t)(llElapsedUs / 1000);
    if (ulElapsedMs < pstCh->stDef.deadline_ms) {
        portEXIT_CRITICAL(&s_xBeatLock);
        return;
    }
    /* Deadline exceeded. Each period of silence runs ONE stage; every
     * branch re-arms the full deadline (matches the proven 180-s restart
     * grid of the former connectivity watchdog). */
    pstCh->bInTimeout = true;
    if (pstCh->ucSoftCount < pstCh->stDef.max_soft) {
        pstCh->ucSoftCount++;
        bSoftStage = true;
    } else if (pstCh->stDef.escalate_reboot) {
        bEscalate = true;
    }
    ucSoft = pstCh->ucSoftCount;
    pstCh->llLastBeatUs = llNowUs;
    portEXIT_CRITICAL(&s_xBeatLock);

    if (bSoftStage) {
        ESP_LOGW(TAG, "channel '%s': no progress for %u ms — recovery %u/%u",
                 pstCh->stDef.name, (unsigned)ulElapsedMs,
                 (unsigned)ucSoft, (unsigned)pstCh->stDef.max_soft);
        LOG_EMIT2(LOG_LEVEL_WARN, LOG_MOD_SYSTEM, LOG_EVT_WD_TIMEOUT,
                  ulId, ucSoft, pstCh->stDef.name);
        publish_wd_event(EVT_WD_TIMEOUT, ulId, (int)ulElapsedMs);
        if (pstCh->stDef.recover) {
            publish_wd_event(EVT_WD_RECOVERY_STARTED, ulId, ucSoft);
            (void)pstCh->stDef.recover(pstCh->stDef.arg);
        }
        return;
    }
    if (bEscalate) {
        escalate(ulId, pstCh);
        /* If the brake/probe blocked the reboot: keep soft-recovering. */
        if (pstCh->stDef.recover) (void)pstCh->stDef.recover(pstCh->stDef.arg);
    }
    /* warn-only channel without escalation: already re-armed above */
}

/* wd_task — the "app_wd" task: check all channels every 2 s, feed the TWDT.
 *
 * Subscribes itself to the ESP-IDF task watchdog (60 s, PANIC) so a hang of the
 * supervisor — or a recover() hook that blocks, e.g. fp_ws_restart joining a stuck
 * client task — ends in a TWDT panic reboot instead of a silent loss of supervision.
 * Called by: FreeRTOS (created in wd_start, prio 6, core 0, 3 KB stack)
 * Calls: check_channel, esp_task_wdt_add/reset
 */
static void wd_task(void *pvArg)
{
    (void)pvArg;
    esp_task_wdt_add(NULL);            /* the supervisor is supervised */
    for (;;) {
        int64_t llNow = esp_timer_get_time();
        for (uint32_t i = 0; i < WD_MAX_CHANNELS; i++)
            if (s_astCh[i].bUsed) check_channel(i, &s_astCh[i], llNow);
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(WD_CHECK_PERIOD_MS));
    }
}

/* wd_start — create the check task (idempotent). Call LAST in the boot sequence,
 * after every heartbeat source is running (otherwise the 15-s channels would time
 * out during init).
 *
 * Called by: main_init (main.c), after watchdog_table_register_all and tm_start_all
 */
esp_err_t wd_start(void)
{
    if (s_hTask) return ESP_OK;
    if (xTaskCreatePinnedToCore(wd_task, "app_wd", 3072, NULL, 6,
                                &s_hTask, 0) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
