// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "debug.h"
#include "logging.h"
#include <stdarg.h>
#include <string.h>
#include <stdio.h>

/* =============================================================
 * debug.c — the legacy logging() facade (console printf + bridge
 * into the structured logging ring).
 *
 * Every logging(target, level, tag, fmt, ...) call in the firmware
 * ends in logging_output(): level gate against the module threshold
 * s_eLevel, printf-format the text once, hand a truncated copy to the
 * structured logging component (LOG_MOD_APP/LOG_EVT_TEXT, pulled by the
 * server via log_read), and print the "[L<level>][tag] text" line to
 * the console. The former datapoint-driven target/flag logic
 * (DATA_LOGGING_ALLOW_REMOTE) and the console probe were removed on
 * 10.11.2026: nothing ever wrote the datapoint, so the facade always
 * ran its "unconfigured -> print locally" branch while paying a
 * data_store mutex per call.
 *
 * Context: runs in the CALLER's task; uses ~600 B of stack for the two
 * format buffers. Takes no lock. Upstream: all modules. Downstream:
 * logging (components/logging), stdio.
 * ============================================================= */

/* LOG_MSG_MAX: formatted payload; LOG_LINE_MAX: payload + "[Lx][tag][f:l] ". */
#define LOG_MSG_MAX   256
#define LOG_LINE_MAX  (LOG_MSG_MAX + 96)

/* Module threshold (debug_init). */
static debug_level_t s_eLevel = DBG_LVL_VERBOSE;

/* debug_init — set the module threshold and print the first console line.
 *
 * Always returns true.
 * Called by: main_init (src/main/main.c), with DBG_LVL_VERBOSE
 * Related: s_eLevel
 */
bool debug_init(debug_level_t eInitialLevel)
{
    s_eLevel = eInitialLevel;
    logging(LOG_TARGET_LOCAL, DBG_LVL_LOW, "debug", "init, level=%d", (int)eInitialLevel);
    return true;
}

/* logging_output — the implementation behind the logging() macro.
 *
 * Steps: (1) drop if eMsgLevel is below s_eLevel; (2) vsnprintf the payload;
 * (3) mirror into the structured ring as a LOG_MOD_APP/LOG_EVT_TEXT record
 * (level map VERBOSE->TRACE, MEDIUM->DEBUG, LOW->INFO; text truncated to
 * "tag: msg" within LOG_MAX_TEXT) — a line the ring drops as a repeat is not
 * printed either; (4) build "[L<lvl>][tag][file:line] msg" and printf it.
 * eTarget is accepted for source compatibility and ignored.
 * Runs in the caller's task; ~600 B stack; no lock.
 * Called by: logging() macro everywhere; INIT_STEP in main.c
 * Calls: logging_is_enabled_fast, logging_emit, printf
 * Related: s_eLevel
 */
void logging_output(log_target_t eTarget, debug_level_t eMsgLevel,
                    const char *pstrTag, const char *pstrFile, int slLine,
                    const char *pstrFmt, ...)
{
    (void)eTarget;
    /* Filter: emit the message only if its level >= threshold. */
    if ((int)eMsgLevel < (int)s_eLevel) return;

    /* Format the payload text once. */
    char strMsg[LOG_MSG_MAX];
    va_list args;
    va_start(args, pstrFmt);
    vsnprintf(strMsg, sizeof(strMsg), pstrFmt, args);
    va_end(args);

    /* Facade into the structured logging ring (work package 3): the legacy
     * levels map LOW->INFO, MEDIUM->DEBUG, VERBOSE->TRACE; the tag travels
     * in the (truncated) text. Emit has its own fast gate + never logs. */
    {
        static const log_level_t aeMap[] = {
            [DBG_LVL_VERBOSE] = LOG_LEVEL_TRACE,
            [DBG_LVL_MEDIUM]  = LOG_LEVEL_DEBUG,
            [DBG_LVL_LOW]     = LOG_LEVEL_INFO,
        };
        log_level_t eLvl = ((unsigned)eMsgLevel <= DBG_LVL_LOW)
                               ? aeMap[eMsgLevel] : LOG_LEVEL_INFO;
        if (logging_is_enabled_fast(eLvl)) {
            char strRec[LOG_MAX_TEXT];
            /* Bounded precisions keep the line within the record text. */
            snprintf(strRec, sizeof(strRec), "%.14s: %.31s", pstrTag, strMsg);
            /* Dropped as a repeat (identical line within 60 s): the
             * console stays quiet as well — the ring emits ONE "xN" summary. */
            if (!logging_emit(eLvl, LOG_MOD_APP, LOG_EVT_TEXT, NULL, 0, strRec))
                return;
        }
    }

    /* Build the complete line; optionally with file:line (source location). */
    char strLine[LOG_LINE_MAX];
    if (pstrFile) {
        const char *pstrBase = strrchr(pstrFile, '/');
        pstrBase = pstrBase ? pstrBase + 1 : pstrFile;
        snprintf(strLine, sizeof(strLine), "[L%d][%s][%s:%d] %s",
                 (int)eMsgLevel, pstrTag, pstrBase, slLine, strMsg);
    } else {
        snprintf(strLine, sizeof(strLine), "[L%d][%s] %s",
                 (int)eMsgLevel, pstrTag, strMsg);
    }
    printf("%s\n", strLine);
}
