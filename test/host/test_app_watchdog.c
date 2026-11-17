// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the application watchdog (src/components/watchdog): the
 * real app_watchdog.c on the FreeRTOS mock with a controllable clock. One
 * scan() runs the check task for exactly one pass over all channels; the
 * RTC_NOINIT record is a plain static on the host, so calling wd_init()
 * again behaves like a soft reset (record kept), which is how the reboot
 * diagnosis and the reboot-loop brake are exercised.
 *
 * Covers: registration checks, deadline boundary, staged recovery (soft
 * stages -> escalation), recovery by heartbeat, warn-only channels, the
 * reboot gate probe, refused/missing reboot hook, boot diagnosis, the
 * brake after 3 watchdog reboots and its release, and heartbeats that
 * arrive while a scan is in progress.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app_watchdog.h"
#include "stub_event_log.h"
#include "tcheck.h"

/* ---- injected hooks --------------------------------------------------------- */
static int      s_aiRecover[WD_MAX_CHANNELS];   /* recover() calls per channel     */
static int      s_iRecoverDepth;                /* critical nesting seen in recover */
static int      s_iRebootCalls;
static uint32_t s_ulRebootDelay;
static bool     s_bRebootAccept = true;
static bool     s_bLinkUp = true;
static int      s_iProbeCalls;

/* Side effect of channel 0's recover(): the action takes time and another
 * task reports progress meanwhile (see suite_beat_during_scan). */
static int64_t  s_llRecoverTakesUs;
static int      s_iBeatDuringRecover = -1;

static bool recover(void *arg)
{
    int id = (int)(intptr_t)arg;
    s_aiRecover[id]++;
    s_iRecoverDepth = g_mock_rtos.critical_depth;
    if (id == 0 && s_llRecoverTakesUs) {
        g_mock_time_us += s_llRecoverTakesUs;
        if (s_iBeatDuringRecover >= 0) wd_heartbeat((uint32_t)s_iBeatDuringRecover);
    }
    return true;
}
static bool probe_link(void *arg) { (void)arg; s_iProbeCalls++; return s_bLinkUp; }
static bool reboot_hook(uint32_t ulDelayMs)
{
    s_iRebootCalls++; s_ulRebootDelay = ulDelayMs;
    return s_bRebootAccept;
}

static TaskHandle_t s_hTask;

/* One pass of the check task (it leaves at its vTaskDelay). */
static void scan(void)
{
    g_mock_rtos.delay_budget = 0;
    mock_task_run(s_hTask);
}
static void advance_ms(int64_t ms) { g_mock_time_us += ms * 1000; }

static void clear_counters(void)
{
    stub_rec_clear();
    memset(s_aiRecover, 0, sizeof s_aiRecover);
    s_iRebootCalls = 0; s_iProbeCalls = 0; s_ulRebootDelay = 0;
}

static int info_id(const stub_event_t *e)     { evt_task_info_t s; memcpy(&s, e->data, sizeof s); return s.ucTaskId; }
static int info_reason(const stub_event_t *e) { evt_task_info_t s; memcpy(&s, e->data, sizeof s); return s.slReason; }

/* Simulated soft reset: runtime tables cleared, RTC record kept. */
static void soft_reset(void)
{
    wd_init();
    clear_counters();
}

/* Channel set used by most suites (ids as in the project table):
 *   0 session-like: 10 s, 2 soft stages, then reboot if the link is up
 *   1 pump-like:     2 s, 1 soft stage, then reboot (no probe)
 *   2 bus-like:      5 s, recover forever, never reboot
 *   3 warn-only:     4 s, no recover action, no reboot                      */
static void register_set(void)
{
    wd_channel_def_t a = { .name = "session", .deadline_ms = 10000, .max_soft = 2, .recover = recover,
                           .reboot_allowed = probe_link, .escalate_reboot = true, .arg = (void *)0 };
    wd_channel_def_t b = { .name = "pump", .deadline_ms = 2000, .max_soft = 1, .recover = recover,
                           .escalate_reboot = true, .arg = (void *)1 };
    wd_channel_def_t c = { .name = "canopen", .deadline_ms = 5000, .max_soft = 255, .recover = recover,
                           .escalate_reboot = false, .arg = (void *)2 };
    wd_channel_def_t d = { .name = "warn", .deadline_ms = 4000, .max_soft = 1 };
    TCHECK(wd_register(0, &a) == ESP_OK && wd_register(1, &b) == ESP_OK &&
           wd_register(2, &c) == ESP_OK && wd_register(3, &d) == ESP_OK, "channel set registered");
}
/* Keep every channel except `except` (or none for -1) alive. */
static void beat_all_but(int except)
{
    for (int i = 0; i < 4; i++) if (i != except) wd_heartbeat((uint32_t)i);
}

/* ---- suites ---------------------------------------------------------------- */

static void suite_init_register(void)
{
    wd_boot_diag_t stDiag;
    memset(&stDiag, 0xAA, sizeof stDiag);
    TCHECK(wd_init() == ESP_OK, "init");
    TCHECK(wd_boot_diag_get(&stDiag) == false && !stDiag.bValid && stDiag.ucRebootsWithoutSuccess == 0,
           "power-on: no watchdog diagnosis, brake counter 0");
    TCHECK(wd_boot_diag_get(NULL) == false, "diag_get tolerates NULL");

    wd_channel_def_t d = { .name = "x", .deadline_ms = 1000 };
    TCHECK(wd_register(WD_MAX_CHANNELS, &d) == ESP_ERR_INVALID_ARG, "channel id 8 rejected");
    TCHECK(wd_register(0, NULL) == ESP_ERR_INVALID_ARG, "NULL definition rejected");
    d.name = NULL;
    TCHECK(wd_register(0, &d) == ESP_ERR_INVALID_ARG, "missing name rejected");
    d.name = "x"; d.deadline_ms = 0;
    TCHECK(wd_register(0, &d) == ESP_ERR_INVALID_ARG, "deadline 0 rejected");

    /* Unregistered / invalid channels are ignored everywhere. */
    wd_heartbeat(0); wd_heartbeat(WD_MAX_CHANNELS); wd_heartbeat(0xFFFFFFFFu);
    wd_checkpoint(0, 5); wd_checkpoint(WD_MAX_CHANNELS, 5);
    TCHECK(g_stub_event_count == 0 && g_stub_log_count == 0, "heartbeat/checkpoint on unknown channels do nothing");

    wd_reboot_hook_set(reboot_hook);
    register_set();
    d.deadline_ms = 1000;
    TCHECK(wd_register(1, &d) == ESP_ERR_INVALID_STATE, "registering a channel twice -> INVALID_STATE");

    g_mock_rtos.task_create_fail = 1;
    TCHECK(wd_start() == ESP_ERR_NO_MEM, "start: task creation failure -> NO_MEM");
    TCHECK(wd_start() == ESP_OK, "start succeeds on retry");
    TCHECK(wd_start() == ESP_OK && g_mock_rtos.task_count == 1, "start is idempotent (one task)");
    s_hTask = mock_task_find("app_wd");
    TCHECK(s_hTask && s_hTask->prio == 6 && s_hTask->core == 0, "check task app_wd, prio 6, core 0");
}

static void suite_deadline_and_recovery(void)
{
    clear_counters();
    int iReset0 = g_mock_rtos.twdt_reset;
    scan();
    TCHECK(g_mock_rtos.twdt_add >= 1 && g_mock_rtos.twdt_reset == iReset0 + 1,
           "check task is subscribed to the TWDT and feeds it once per scan");
    TCHECK(g_stub_event_count == 0, "nothing happens inside the deadlines");

    /* Pump channel (2 s): 1999 ms silent is fine, 2000 ms is a timeout. */
    beat_all_but(-1);
    advance_ms(1999);
    scan();
    TCHECK(s_aiRecover[1] == 0 && stub_event_n(EVT_WD_TIMEOUT) == 0, "1999 ms < deadline: no timeout");
    advance_ms(1);
    scan();
    TCHECK(stub_event_n(EVT_WD_TIMEOUT) == 1 && s_aiRecover[1] == 1, "2000 ms: timeout, soft recovery 1");
    const stub_event_t *e = stub_event_last(EVT_WD_TIMEOUT);
    TCHECK(e && info_id(e) == 1 && info_reason(e) == 2000, "TIMEOUT event: channel 1, 2000 ms silent");
    e = stub_event_last(EVT_WD_RECOVERY_STARTED);
    TCHECK(e && info_id(e) == 1 && info_reason(e) == 1, "RECOVERY_STARTED event: soft count 1");
    const stub_log_t *l = stub_log_last(LOG_EVT_WD_TIMEOUT);
    TCHECK(l && l->level == LOG_LEVEL_WARN && l->module == LOG_MOD_SYSTEM && l->argc == 2 &&
           l->args[0] == 1 && l->args[1] == 1 && strcmp(l->text, "pump") == 0,
           "WD_TIMEOUT log record: channel, soft count, name");
    TCHECK(s_iRecoverDepth == 0 && e->critical_depth == 0 && l->critical_depth == 0,
           "recover / publish / log run outside the beat lock");
    TCHECK(s_aiRecover[0] == 0 && s_aiRecover[2] == 0, "other channels untouched");

    /* The stage re-armed the deadline: the next scan is quiet. */
    scan();
    TCHECK(stub_event_n(EVT_WD_TIMEOUT) == 1, "one stage per silent period (re-armed)");

    /* Heartbeat after a timeout: recovery reported once. */
    wd_heartbeat(1);
    TCHECK(stub_event_n(EVT_WD_RECOVERY_SUCCESS) == 1, "heartbeat after timeout -> RECOVERY_SUCCESS");
    e = stub_event_last(EVT_WD_RECOVERY_SUCCESS);
    TCHECK(e && info_id(e) == 1 && info_reason(e) == 1, "RECOVERY_SUCCESS carries the soft count");
    l = stub_log_last(LOG_EVT_WD_RECOVERED);
    TCHECK(l && l->level == LOG_LEVEL_INFO && l->args[0] == 1 && l->args[1] == 1, "WD_RECOVERED log record");
    wd_heartbeat(1);
    TCHECK(stub_event_n(EVT_WD_RECOVERY_SUCCESS) == 1, "further heartbeats are silent");

    /* The soft counter restarted: the next silence is stage 1 again, no reboot. */
    clear_counters();
    advance_ms(2000);
    beat_all_but(1);
    scan();
    TCHECK(s_aiRecover[1] == 1 && s_iRebootCalls == 0, "after a recovery the stages start over");
    wd_heartbeat(1);
}

static void suite_warn_only_and_no_reboot(void)
{
    clear_counters();
    beat_all_but(-1);

    /* Channel 3: no recover action. Stage 1 warns, later stages are silent re-arms. */
    advance_ms(4000);
    beat_all_but(3);
    scan();
    TCHECK(stub_event_n(EVT_WD_TIMEOUT) == 1 && stub_event_n(EVT_WD_RECOVERY_STARTED) == 0,
           "warn-only channel: TIMEOUT without RECOVERY_STARTED");
    advance_ms(4000);
    beat_all_but(3);
    scan();
    advance_ms(4000);
    beat_all_but(3);
    scan();
    TCHECK(stub_event_n(EVT_WD_TIMEOUT) == 1 && s_iRebootCalls == 0,
           "soft stages exhausted, no escalation configured: nothing further");
    wd_heartbeat(3);
    TCHECK(stub_event_n(EVT_WD_RECOVERY_SUCCESS) == 1, "warn-only channel reports its recovery");

    /* Channel 2: recover on every silent period, never a reboot. */
    clear_counters();
    for (int i = 0; i < 6; i++) {
        advance_ms(5000);
        beat_all_but(2);
        scan();
    }
    TCHECK(s_aiRecover[2] == 6 && s_iRebootCalls == 0, "max_soft 255: recover each period, never reboot (%d)",
           s_aiRecover[2]);
    const stub_event_t *e = stub_event_last(EVT_WD_RECOVERY_STARTED);
    TCHECK(e && info_reason(e) == 6, "soft count keeps counting (6)");
    wd_heartbeat(2);
}

static void suite_escalation(void)
{
    clear_counters();
    beat_all_but(-1);
    wd_checkpoint(0, 0x1234);

    /* Session channel: 2 soft stages. */
    for (int i = 0; i < 2; i++) {
        advance_ms(10000);
        beat_all_but(0);
        scan();
    }
    TCHECK(s_aiRecover[0] == 2 && s_iRebootCalls == 0 && s_iProbeCalls == 0, "two soft stages before escalation");

    /* Third silent period, link down: the probe vetoes the reboot, recover continues. */
    s_bLinkUp = false;
    advance_ms(10000);
    beat_all_but(0);
    scan();
    TCHECK(s_iProbeCalls == 1 && s_iRebootCalls == 0, "probe says link down: no reboot");
    TCHECK(s_aiRecover[0] == 3, "soft recovery continues while the reboot is vetoed");
    TCHECK(stub_event_n(EVT_WD_REBOOT_REQUESTED) == 0, "no REBOOT_REQUESTED event");

    /* Link up, but the hook refuses (e.g. OTA in progress). */
    s_bLinkUp = true; s_bRebootAccept = false;
    advance_ms(10000);
    beat_all_but(0);
    scan();
    TCHECK(s_iRebootCalls == 1 && s_ulRebootDelay == 2000, "reboot hook called with a 2-s delay");
    soft_reset();                               /* peek: what would the next boot report? */
    wd_boot_diag_t stDiag;
    TCHECK(wd_boot_diag_get(&stDiag) == false, "refused reboot leaves no pending diagnosis");
    TCHECK(stDiag.ucRebootsWithoutSuccess == 1, "the attempt still counts towards the brake");

    /* soft_reset cleared the channels: set up again and escalate for real. */
    register_set();
    wd_checkpoint(0, 0x1234);
    s_bRebootAccept = true;
    g_mock_time_us = 500 * 1000000LL;           /* uptime 500 s */
    beat_all_but(-1);
    for (int i = 0; i < 3; i++) {
        advance_ms(10000);
        beat_all_but(0);
        scan();
    }
    TCHECK(s_iRebootCalls == 1, "third silent period escalates to a reboot");
    const stub_event_t *e = stub_event_last(EVT_WD_REBOOT_REQUESTED);
    TCHECK(e && info_id(e) == 0 && info_reason(e) == 0x1234, "REBOOT_REQUESTED: channel + checkpoint");
    const stub_log_t *l = stub_log_last(LOG_EVT_WD_REBOOT);
    TCHECK(l && l->level == LOG_LEVEL_ERROR && l->args[0] == 0 && l->args[1] == 0x1234 &&
           strcmp(l->text, "session") == 0, "WD_REBOOT log record");

    /* Next boot: the diagnosis is available exactly once. */
    soft_reset();
    memset(&stDiag, 0, sizeof stDiag);
    TCHECK(wd_boot_diag_get(&stDiag) == true, "after the reboot: diagnosis valid");
    TCHECK(stDiag.ucChannel == 0 && stDiag.usCheckpoint == 0x1234 && stDiag.ucSoftCount == 2,
           "diagnosis: channel 0, checkpoint 0x1234, 2 soft recoveries");
    TCHECK(stDiag.ulUptimeS == 530, "diagnosis: uptime at the reboot (%u s)", (unsigned)stDiag.ulUptimeS);
    TCHECK(stDiag.ucRebootsWithoutSuccess == 2, "brake counter 2 (refused attempt + reboot)");
    soft_reset();
    TCHECK(wd_boot_diag_get(&stDiag) == false && stDiag.ucRebootsWithoutSuccess == 2,
           "a later non-watchdog reset reports no diagnosis but keeps the brake counter");
}

static void suite_brake(void)
{
    /* Brake counter is 2. Pump channel: 1 soft stage, then reboot -> counter 3. */
    register_set();
    beat_all_but(-1);
    for (int i = 0; i < 2; i++) {
        advance_ms(2000);
        beat_all_but(1);
        scan();
    }
    TCHECK(s_iRebootCalls == 1, "third watchdog reboot still allowed");
    soft_reset();
    wd_boot_diag_t stDiag;
    TCHECK(wd_boot_diag_get(&stDiag) && stDiag.ucChannel == 1 && stDiag.ucRebootsWithoutSuccess == 3,
           "diagnosis: channel 1, brake counter 3");

    /* Fourth time: the brake holds, logged once per episode, recover continues. */
    register_set();
    beat_all_but(-1);
    for (int i = 0; i < 4; i++) {
        advance_ms(2000);
        beat_all_but(1);
        scan();
    }
    TCHECK(s_iRebootCalls == 0, "brake active: no reboot after %d WD reboots without success", WD_REBOOT_BRAKE_MAX);
    TCHECK(stub_event_n(EVT_WD_RECOVERY_FAILED) == 1 && stub_log_n(LOG_EVT_WD_BRAKE) == 1,
           "brake reported once for the episode, not every period");
    const stub_event_t *e = stub_event_last(EVT_WD_RECOVERY_FAILED);
    TCHECK(e && info_id(e) == 1 && info_reason(e) == 3, "RECOVERY_FAILED: channel + reboot count");
    TCHECK(s_aiRecover[1] == 4, "soft recovery keeps running under the brake (%d)", s_aiRecover[1]);

    /* A heartbeat ends the episode; the next episode reports the brake again. */
    wd_heartbeat(1);
    clear_counters();
    for (int i = 0; i < 2; i++) {
        advance_ms(2000);
        beat_all_but(1);
        scan();
    }
    TCHECK(stub_log_n(LOG_EVT_WD_BRAKE) == 1 && s_iRebootCalls == 0, "new episode: brake reported again");

    /* Session success releases the brake. */
    wd_session_success_note();
    advance_ms(2000);
    beat_all_but(1);
    scan();
    TCHECK(s_iRebootCalls == 1, "after a session success reboots are allowed again");
    soft_reset();
    TCHECK(wd_boot_diag_get(&stDiag) && stDiag.ucRebootsWithoutSuccess == 1, "brake counter restarted at 1");
    wd_session_success_note();

    /* Escalation without an injected hook: nothing is persisted. */
    register_set();
    wd_reboot_hook_set(NULL);
    beat_all_but(-1);
    for (int i = 0; i < 2; i++) {
        advance_ms(2000);
        beat_all_but(1);
        scan();
    }
    TCHECK(stub_event_n(EVT_WD_REBOOT_REQUESTED) == 0, "no hook: no REBOOT_REQUESTED");
    soft_reset();
    TCHECK(wd_boot_diag_get(&stDiag) == false && stDiag.ucRebootsWithoutSuccess == 0,
           "no hook: no diagnosis, brake counter unchanged");
    wd_reboot_hook_set(reboot_hook);
}

/* A heartbeat that arrives while the scan is in progress must count as
 * progress. The scan samples the time once; channel 0's recovery action then
 * takes 50 ms during which channel 1 (2-s deadline) reports a completed
 * cycle. Channel 1's last beat is now newer than the scan's timestamp. */
static void suite_beat_during_scan(void)
{
    register_set();
    beat_all_but(-1);
    clear_counters();

    advance_ms(10000);
    beat_all_but(0);
    s_llRecoverTakesUs = 50 * 1000;
    s_iBeatDuringRecover = 1;
    scan();
    s_llRecoverTakesUs = 0; s_iBeatDuringRecover = -1;

    TCHECK(s_aiRecover[0] == 1, "channel 0 ran its soft recovery");
    TCHECK(s_aiRecover[1] == 0, "channel 1 beat during the scan: no recovery action (%d)", s_aiRecover[1]);
    TCHECK(stub_event_n(EVT_WD_TIMEOUT) == 1, "exactly one TIMEOUT (channel 0), none for channel 1 (%d)",
           stub_event_n(EVT_WD_TIMEOUT));
    TCHECK(s_iRebootCalls == 0, "no reboot");

    /* And the fresh beat still expires normally afterwards. */
    clear_counters();
    advance_ms(1900);
    wd_heartbeat(0); wd_heartbeat(2); wd_heartbeat(3);
    scan();
    TCHECK(s_aiRecover[1] == 0, "1.9 s after that beat: still fine");
    advance_ms(100);
    scan();
    TCHECK(s_aiRecover[1] == 1, "2.0 s after that beat: timeout as usual");
    wd_heartbeat(0); wd_heartbeat(1);
}

int main(void)
{
    mock_rtos_reset();
    suite_init_register();
    if (s_hTask) {
        suite_deadline_and_recovery();
        suite_warn_only_and_no_reboot();
        suite_escalation();
        suite_brake();
        suite_beat_during_scan();
    }
    TCHECK(g_mock_rtos.critical_depth == 0 && g_mock_rtos.critical_unbalanced == 0, "beat lock balanced");
    return tcheck_summary("test_app_watchdog");
}
