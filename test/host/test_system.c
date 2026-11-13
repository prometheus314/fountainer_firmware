// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/core/system.c (the deferred reboot path): the reboot task
 * is created with the requested delay, and when it runs it waits first, then
 * calls the injected pre-reboot hook (relay off / WLAN teardown on the
 * target), flushes the log and only then restarts. Task creation failure is
 * reported; a missing hook is tolerated.
 */
#include <stdarg.h>
#include <string.h>
#include "tcheck.h"
#include "system.h"
#include "debug.h"
#include "logging.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"

int g_mock_crit_depth;

/* Call recorder: one letter per step, in call order. */
static char s_acSeq[32];
static void seq(char c) { size_t n = strlen(s_acSeq); if (n + 1 < sizeof s_acSeq) { s_acSeq[n] = c; s_acSeq[n + 1] = 0; } }

static struct {
    TaskFunction_t pfnTask; char acName[16]; uint32_t ulStack; UBaseType_t uxPrio;
    int slCreates; BaseType_t xCreateRet;
    TickType_t xDelay; uint32_t ulFlushMs;
    int slLogs; char acLastLog[128];
} m = { .xCreateRet = pdPASS };

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *h)
{
    (void)arg; (void)h;
    m.slCreates++;
    if (m.xCreateRet != pdPASS) return m.xCreateRet;
    m.pfnTask = fn; snprintf(m.acName, sizeof m.acName, "%s", name); m.ulStack = stack; m.uxPrio = prio;
    return pdPASS;
}
void vTaskDelay(TickType_t t) { m.xDelay = t; seq('d'); }
TickType_t xTaskGetTickCount(void) { return 0; }
void esp_restart(void) { seq('R'); }
void logging_flush(uint32_t ms) { m.ulFlushMs = ms; seq('f'); }
void logging_output(log_target_t t, debug_level_t l, const char *tag, const char *file, int line,
                    const char *fmt, ...)
{
    (void)t; (void)l; (void)tag; (void)file; (void)line;
    va_list ap; va_start(ap, fmt); vsnprintf(m.acLastLog, sizeof m.acLastLog, fmt, ap); va_end(ap);
    m.slLogs++;
    if (strstr(m.acLastLog, "rebooting now")) seq('l');
}
static void hook(void) { seq('h'); }

int main(void)
{
    /* request: task created, nothing else happens yet */
    TCHECK(system_reboot_deferred(800), "reboot request accepted");
    TCHECK(m.slCreates == 1 && m.pfnTask && !strcmp(m.acName, "reboot") && m.ulStack == 4096 && m.uxPrio == 6,
           "task 'reboot' created (stack %u, prio %u)", (unsigned)m.ulStack, (unsigned)m.uxPrio);
    TCHECK(s_acSeq[0] == '\0' && strstr(m.acLastLog, "800 ms"), "request only logs: %s", m.acLastLog);

    /* run the task without a hook */
    m.pfnTask(NULL);
    TCHECK(!strcmp(s_acSeq, "dlfR"), "no hook: delay, log, flush, restart (%s)", s_acSeq);
    TCHECK(m.xDelay == pdMS_TO_TICKS(800) && m.ulFlushMs == 200, "delay 800 ms, flush 200 ms");

    /* with the hook: it runs after the delay and before flush + restart */
    s_acSeq[0] = 0;
    system_pre_reboot_hook_set(hook);
    TCHECK(system_reboot_deferred(10000), "second request accepted");
    m.pfnTask(NULL);
    TCHECK(!strcmp(s_acSeq, "dlhfR"), "hook between the delay and the restart (%s)", s_acSeq);
    TCHECK(m.xDelay == pdMS_TO_TICKS(10000), "delay of the latest request used");

    /* hook can be removed again */
    s_acSeq[0] = 0;
    system_pre_reboot_hook_set(NULL);
    system_reboot_deferred(0);
    m.pfnTask(NULL);
    TCHECK(!strcmp(s_acSeq, "dlfR") && m.xDelay == 0, "hook removed, zero delay (%s)", s_acSeq);

    /* task creation failure is reported to the caller */
    m.xCreateRet = pdFALSE; s_acSeq[0] = 0;
    TCHECK(!system_reboot_deferred(500) && s_acSeq[0] == '\0', "task creation failure -> false, nothing run");
    return tcheck_summary("system");
}
