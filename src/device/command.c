// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "command.h"
#include "pump_task.h"
#include "hal.h"
#include "system.h"
#include "task_measure.h"
#include "debug.h"
#include <string.h>

/* =============================================================
 * command.c — maps protocol control actions onto pump/system calls.
 *
 * Two steps: command_protocol_map() turns the wire vocabulary
 * (set_state/turn_on_duration/restart/reboot/wd_fault) into a
 * command_t; command_execute() is the single place that calls into
 * pump_task (pump_request_*, pump_mode_set), core/system (reboot)
 * and task_measure (test hang). Stateless; thread-safety comes from
 * the callees (pump_task mutex). Runs in the caller's context: the
 * WS client task (task_com_apply_command via fp_session) or the
 * local maintenance server (local_protocol -> task_com_apply_command).
 * The CAN path (Fon_Pump_Command) bypasses this module and calls the
 * pure pump manager directly from the pump cycle (poll_command_dps).
 * ============================================================= */

#define TAG "command"
/* turn_on_duration: duration_steps unit (seconds per step). */
#define DURATION_STEP_S 30u

/* command_init — no-op placeholder (logs only); kept for the init sequence.
 *
 * Called by: main_init (INIT_STEP, src/main/main.c)
 */
bool command_init(void)
{
    logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "init");
    return true;
}

/* command_protocol_map — translate a wire command into a command_t.
 *
 * Vocabulary (case-sensitive): set_state + target_state On|Off|Auto|Manual,
 * turn_on_duration (+ duration_steps -> ulArg), restart, reboot, wd_fault (test,
 * ulArg = seconds). Returns false (logged) for an unknown command or target —
 * task_com then answers "rejected"/"unknown_command". The network-level
 * "link_fault" command is intercepted earlier in task_com_apply_command.
 * Called by: task_com_apply_command (src/network/task_com.c)
 * Related: command_execute, command_id_t
 */
bool command_protocol_map(const char *pstrCmd, const char *pstrTarget,
                          uint32_t ulSteps, command_t *pstOut)
{
    if (!pstrCmd || !pstOut) return false;

    if (!strcmp(pstrCmd, "set_state")) {
        /* target_state per spec: On | Off | Auto | Manual (case-sensitive). */
        if      (pstrTarget && !strcmp(pstrTarget, "On"))     *pstOut = (command_t){CMD_RELAY_ON, 0};
        else if (pstrTarget && !strcmp(pstrTarget, "Off"))    *pstOut = (command_t){CMD_RELAY_OFF, 0};
        else if (pstrTarget && !strcmp(pstrTarget, "Auto"))   *pstOut = (command_t){CMD_AUTO, 0};
        else if (pstrTarget && !strcmp(pstrTarget, "Manual")) *pstOut = (command_t){CMD_MANUAL, 0};
        else { logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "set_state: unbekannter target_state: %s",
                       pstrTarget ? pstrTarget : "(missing)"); return false; }
    }
    else if (!strcmp(pstrCmd, "turn_on_duration")) *pstOut = (command_t){CMD_RELAY_ON_DURATION, ulSteps};
    else if (!strcmp(pstrCmd, "restart"))          *pstOut = (command_t){CMD_RESTART, 0};
    else if (!strcmp(pstrCmd, "reboot"))           *pstOut = (command_t){CMD_REBOOT, 0};
    else if (!strcmp(pstrCmd, "wd_fault"))         *pstOut = (command_t){CMD_WD_FAULT, ulSteps};
    else { logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "unbekanntes Kommando: %s", pstrCmd); return false; }
    return true;
}

/* command_execute — the single execution point: dispatch a command_t.
 *
 * Relay/mode commands go to pump_task (which applies the pump manager's rules:
 * fault latch, min-off, starts/hour, no start above OFF pressure -> bOk=false
 * means "refused"). CMD_RELAY_ON_DURATION converts steps*30 s into seconds
 * (pump_manager clamps to PM_MANUAL_MAX_ON_S). CMD_REBOOT switches the pump
 * off first, then schedules system_reboot_deferred(800) so the command_result
 * still leaves the device. CMD_WD_FAULT arms a one-shot measure-cycle hang.
 * pstOut (optional) receives bOk, bIsAuto and the current relay state from
 * hal_relay_get. Return value == pstOut->bOk.
 * Called by: task_com_apply_command (cloud WS task + local maintenance session)
 * Calls: pump_request_on/off/restart, pump_mode_set, system_reboot_deferred,
 *        task_measure_test_block_set, hal_relay_get
 * Related: command_protocol_map; WD_CH_MEASURE (exercised by wd_fault)
 */
bool command_execute(const command_t *pstCmd, command_result_t *pstOut)
{
    if (!pstCmd) return false;
    command_result_t stR = {0};
    bool bOk = false;

    switch (pstCmd->eId) {
    case CMD_RELAY_ON:
        bOk = pump_request_on(0);
        break;
    case CMD_RELAY_OFF:
        bOk = pump_request_off();
        break;
    case CMD_RELAY_ON_DURATION:
        /* Saturate: steps * 30 must not wrap (2^31 steps would wrap to 0 =
         * "unlimited", 143165577 steps to 14 s); the pump manager clamps the
         * saturated value to its timed-on ceiling. */
        bOk = pump_request_on(pstCmd->ulArg > UINT32_MAX / DURATION_STEP_S
                                  ? UINT32_MAX
                                  : pstCmd->ulArg * DURATION_STEP_S);
        break;
    case CMD_AUTO:
        bOk = pump_mode_set(PM_MODE_AUTO);
        stR.bIsAuto = true;
        break;
    case CMD_MANUAL:
        bOk = pump_mode_set(PM_MODE_MANUAL);
        break;
    case CMD_RESTART:
        bOk = pump_request_restart();
        break;
    case CMD_REBOOT:
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG, "device reboot requested");
        pump_request_off();              /* relay safely OFF immediately */
        /* Deferred via core/system: command_result goes out first, then the
         * main-injected pre-reboot hook (clean WLAN teardown) + esp_restart. */
        bOk = system_reboot_deferred(800);
        break;
    case CMD_WD_FAULT:
        /* TEST ONLY (signed command): injects a one-shot block into the
         * measure cycle so the WD_MEASURE channel/TWDT can be exercised. */
        logging(LOG_TARGET_AUTO, DBG_LVL_LOW, TAG,
                "wd_fault: blocking measure cycle for %u s (TEST)",
                (unsigned)pstCmd->ulArg);
        task_measure_test_block_set((uint32_t)pstCmd->ulArg);
        bOk = true;
        break;
    default:
        bOk = false;
        break;
    }

    stR.bOk = bOk;
    bool bRelayOn = false;
    if (hal_relay_get(&bRelayOn)) stR.bRelayOn = bRelayOn;
    if (pstOut) *pstOut = stR;
    logging(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, TAG, "execute id=%d ok=%d", (int)pstCmd->eId, (int)bOk);
    return bOk;
}
