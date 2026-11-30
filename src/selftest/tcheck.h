// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * tcheck - shared check macro for host tests (gcc) and the on-target
 * self-test (FW_SELFTEST). Header-only, stdio only; the counters are static
 * per translation unit. Output format (greppable):
 *   [PREFIX]PASS <text>        only with TCHECK_VERBOSE
 *   [PREFIX]FAIL <file:line> <text>
 *   [PREFIX]<suite>: <n> checks, <f> failed
 * TCHECK_PREFIX (e.g. "SELFTEST ") may be defined before the include.
 */
#pragma once
#include <stdio.h>

#ifndef TCHECK_PREFIX
#define TCHECK_PREFIX ""
#endif
#ifndef TCHECK_PRINTF
#define TCHECK_PRINTF printf
#endif

static int s_tcheck_checks;
static int s_tcheck_fails;
#ifdef TCHECK_VERBOSE
static int s_tcheck_verbose = 1;
#else
static int s_tcheck_verbose = 0;
#endif

#define TCHECK(cond, ...)                                                      \
    do {                                                                       \
        s_tcheck_checks++;                                                     \
        if (cond) {                                                            \
            if (s_tcheck_verbose) {                                            \
                TCHECK_PRINTF(TCHECK_PREFIX "PASS ");                          \
                TCHECK_PRINTF(__VA_ARGS__);                                    \
                TCHECK_PRINTF("\n");                                           \
            }                                                                  \
        } else {                                                               \
            s_tcheck_fails++;                                                  \
            TCHECK_PRINTF(TCHECK_PREFIX "FAIL %s:%d ", __FILE__, __LINE__);    \
            TCHECK_PRINTF(__VA_ARGS__);                                        \
            TCHECK_PRINTF("\n");                                               \
        }                                                                      \
    } while (0)

/* Print the summary; returns 0 = all passed (usable as exit code). */
static inline int tcheck_summary(const char *suite)
{
    TCHECK_PRINTF(TCHECK_PREFIX "%s: %d checks, %d failed\n", suite, s_tcheck_checks, s_tcheck_fails);
    return s_tcheck_fails ? 1 : 0;
}

