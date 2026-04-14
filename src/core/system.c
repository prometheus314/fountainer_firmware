// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "system.h"
#include "debug.h"
#include "logging.h"

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"

#define TAG "system"

/* s_pfnPreReboot: main-injected teardown (relay off + WLAN deauth);
 * s_ulDelayMs: delay of the most recent reboot request, read by reboot_task
 * (a second concurrent request overwrites it — harmless, both end in restart). */
static void (*s_pfnPreReboot)(void);
static uint32_t s_ulDelayMs;

/* system_pre_reboot_hook_set — inject the clean pre-reboot teardown.
 *
 * Called by: wire_core_hooks (src/main/main.c) with glue_pre_reboot, which does
 *            hal_relay_set(false) + wlan_com_teardown_for_reboot(1000)
 * Related: reboot_task
 */
void system_pre_reboot_hook_set(void (*pfnHook)(void)) { s_pfnPreReboot = pfnHook; }

/* reboot_task — one-shot FreeRTOS task: wait, run the pre-reboot hook, restart.
 *
 * esp_restart() does not return — it must never run in a caller's context
 * (e.g. the WS session callback still has a command_result to send).
 * Priority 6 (same as pump_task) so the delay and teardown are not starved.
 * After the teardown hook the log is flushed (open repeat summaries, flash
 * queue drained <= 200 ms) so the records of the teardown itself — "rebooting
 * now", WLAN disconnect, WD reboot — survive in the previous-boot slot.
 * Called by: FreeRTOS (created in system_reboot_deferred)
 * Calls: s_pfnPreReboot (glue_pre_reboot), logging_flush, esp_restart
 */
static void reboot_task(void *pvArg)
{
    (void)pvArg;
    vTaskDelay(pdMS_TO_TICKS(s_ulDelayMs));
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "rebooting now");
    if (s_pfnPreReboot) s_pfnPreReboot();     /* clean teardown (injected) */
    logging_flush(200);                       /* repeat summaries + flash queue */
    esp_restart();                            /* does not return */
}

/* system_reboot_deferred — THE device reboot entry point (deferred, own task).
 *
 * Spawns reboot_task, which sleeps ulDelayMs (lets replies/logs drain), runs
 * the injected teardown and calls esp_restart(). Returns false only if the task
 * cannot be created (e.g. out of heap). Does not prevent double requests.
 * Called by: command_execute (CMD_REBOOT, 800 ms), network_config.c
 *            (Network_Save=2/4 and trial rollback), watchdog_table.c (app
 *            watchdog escalation via wd_reboot_hook), app_main (init failure,
 *            10 s)
 * Calls: xTaskCreate(reboot_task)
 * Related: system_pre_reboot_hook_set
 */
bool system_reboot_deferred(uint32_t ulDelayMs)
{
    s_ulDelayMs = ulDelayMs;
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "deferred reboot in %u ms",
            (unsigned)ulDelayMs);
    return xTaskCreate(reboot_task, "reboot", 4096, NULL, 6, NULL) == pdPASS;
}
