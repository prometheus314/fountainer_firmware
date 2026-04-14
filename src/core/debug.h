// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#pragma once
#include <stdbool.h>
#include <stdint.h>

/* =============================================================
 * debug_modul — central text log output via the logging() macro.
 *
 * Levels (1 = most output, 3 = least):
 *   1 DBG_LVL_VERBOSE : high debugging, everything is output
 *   2 DBG_LVL_MEDIUM  : medium
 *   3 DBG_LVL_LOW     : low, only important things
 *
 * A message is output if its msg_level >= the module threshold set by
 * debug_init(). Threshold 1 => everything, threshold 3 => level-3 only.
 * Every line goes to the console (printf) and, subject to the runtime
 * level of the structured logging component, into the log ring.
 * ============================================================= */

typedef enum {
    DBG_LVL_VERBOSE = 1,
    DBG_LVL_MEDIUM  = 2,
    DBG_LVL_LOW     = 3,
} debug_level_t;

/* Output target — first parameter of logging(). Legacy: the remote push
 * sink and the per-target flags are gone (remote diagnostics run over the
 * logging ring, pulled by the server); the value is accepted but ignored. */
typedef enum {
    LOG_TARGET_AUTO = 0,
    LOG_TARGET_LOCAL,
} log_target_t;

/* debug_init: set the module threshold (main_init, first init step). Not
 * synchronized (plain static); set once, early. */
bool debug_init(debug_level_t eInitialLevel);

/* The actual output function; called by the logging() macro.
 * pstrFile/slLine are NULL/0 when built without LOGGING_WITH_PROGRAMMCODE.
 * Runs in the caller's task (~600 B stack), mirrors the text into the
 * structured logging ring (LOG_MOD_APP) and prints to the console. Takes
 * no lock, so it may be called from any context that may printf. */
void logging_output(log_target_t eTarget, debug_level_t eMsgLevel,
                    const char *pstrTag, const char *pstrFile, int slLine,
                    const char *pstrFmt, ...);

/* logging(target, msg_level, tag, fmt, ...) — adds file/line if
 * compiled with -DLOGGING_WITH_PROGRAMMCODE.
 * The project-wide text logging entry point (used by every module). For
 * machine-readable records with stable ids use LOG_EMITx from logging.h. */
#ifdef LOGGING_WITH_PROGRAMMCODE
#define logging(target, msg_level, tag, fmt, ...)                              \
    logging_output((target), (msg_level), (tag), __FILE__, __LINE__,           \
                   fmt, ##__VA_ARGS__)
#else
#define logging(target, msg_level, tag, fmt, ...)                              \
    logging_output((target), (msg_level), (tag), NULL, 0, fmt, ##__VA_ARGS__)
#endif
