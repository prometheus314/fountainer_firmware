// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "watchdog_table.h"

#include "system.h"
#include "wlan_com.h"
#include "fountain_proto.h"
#include "canopen_task.h"

/* Adapters: the component wants (void*)-style probes/actions. */

/* wd_glue_reboot — app_watchdog reboot hook: the deferred core reboot path.
 *
 * Runs in the app_wd task when a channel escalates. Goes through
 * system_reboot_deferred so main's pre-reboot hook (relay OFF, WLAN teardown)
 * executes before esp_restart().
 * Called by: app_watchdog (set via wd_reboot_hook_set)
 * Calls: system_reboot_deferred
 */
static bool wd_glue_reboot(uint32_t ulDelayMs)
{
    return system_reboot_deferred(ulDelayMs);   /* core path incl. pre-reboot hook */
}

/* wd_glue_session_recover — WD_CH_SESSION stage-1 action: hard WS-client restart.
 *
 * app_wd task. Blocks while esp_websocket_client_stop joins the client task.
 * Called by: app_watchdog on a WD_CH_SESSION timeout (up to max_soft = 5 times)
 * Calls: fountain_proto_recover (clientside_protocol fp_task/fp_ws)
 */
static bool wd_glue_session_recover(void *pvArg)
{
    (void)pvArg;
    return fountain_proto_recover();            /* hard WS-client restart */
}

/* wd_glue_link_up — WD_CH_SESSION reboot gate: only reboot while WLAN has an IP.
 *
 * Without a physical link a reboot cannot help; wlan_com keeps retrying.
 * Called by: app_watchdog before escalating WD_CH_SESSION to a reboot
 * Calls: wlan_com_connected_get
 */
static bool wd_glue_link_up(void *pvArg)
{
    (void)pvArg;
    return wlan_com_connected_get();            /* no link -> reboot cannot help */
}

/* wd_glue_can_recover — WD_CH_CANOPEN stage-1 action: reinstall the TWAI driver.
 *
 * Called by: app_watchdog on a WD_CH_CANOPEN timeout (max_soft 255, no reboot)
 * Calls: canopen_recover (device/canopen_task.c)
 */
static bool wd_glue_can_recover(void *pvArg)
{
    (void)pvArg;
    return canopen_recover();                   /* TWAI driver restart */
}

/* s_astChannels — the project's supervision channels (ids from watchdog_table.h).
 * Heartbeat sources: task_table *_cycle_supervised wrappers (MEASURE, MONITOR,
 * PUMP, CANOPEN), main glue_wd_session_alive/_success (SESSION) and
 * glue_wd_event_probe (EVENT). */
static const struct { uint32_t ulId; wd_channel_def_t stDef; } s_astChannels[] = {
    { WD_CH_SESSION, { .name = "session", .deadline_ms = 180000, .max_soft = 5,
                       .recover = wd_glue_session_recover,
                       .reboot_allowed = wd_glue_link_up,
                       .escalate_reboot = true } },
    { WD_CH_MEASURE, { .name = "measure", .deadline_ms = 15000, .max_soft = 1,
                       .escalate_reboot = true } },
    { WD_CH_MONITOR, { .name = "monitor", .deadline_ms = 15000, .max_soft = 1,
                       .escalate_reboot = true } },
    { WD_CH_EVENT,   { .name = "event",   .deadline_ms = 30000, .max_soft = 1,
                       .escalate_reboot = true } },
    /* Pump control is the safety-critical path: a stalled 200-ms cycle gets
     * ONE grace period, then the device reboots (pre-reboot hook forces the
     * relay OFF; the TWDT panic at 60 s remains the hard fallback). */
    { WD_CH_PUMP,    { .name = "pump",    .deadline_ms = 2000,  .max_soft = 1,
                       .escalate_reboot = true } },
    /* CAN is a secondary interface: a stalled cycle (bus-off that does not
     * recover) restarts the TWAI driver — it never reboots the controller. */
    { WD_CH_CANOPEN, { .name = "canopen", .deadline_ms = 5000,  .max_soft = 255,
                       .recover = wd_glue_can_recover,
                       .escalate_reboot = false } },
};

/* watchdog_table_register_all — inject the reboot hook and register all channels.
 *
 * Must run after the event/task managers exist and before wd_start() (main
 * registers the heartbeat hooks in between). Stops at the first error.
 * Called by: main_init
 * Calls: wd_reboot_hook_set, wd_register
 */
esp_err_t watchdog_table_register_all(void)
{
    wd_reboot_hook_set(wd_glue_reboot);
    for (size_t i = 0; i < sizeof(s_astChannels) / sizeof(s_astChannels[0]); i++) {
        esp_err_t err = wd_register(s_astChannels[i].ulId, &s_astChannels[i].stDef);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
