// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * tcheck — gemeinsames Pruefmakro fuer Host-Tests (gcc) und den On-Target-
 * Selbsttest (FW_SELFTEST). Header-only, nur stdio; Zaehler sind je
 * Uebersetzungseinheit statisch. Ausgabeformat (greppbar):
 *   [PREFIX]PASS <text>        nur bei TCHECK_VERBOSE
 *   [PREFIX]FAIL <datei:zeile> <text>
 *   [PREFIX]<suite>: <n> checks, <f> failed
 * TCHECK_PREFIX (z. B. "SELFTEST ") kann vor dem Include definiert werden.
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

/* Zusammenfassung drucken; Rueckgabe 0 = alles gruen (als Exit-Code nutzbar). */
static inline int tcheck_summary(const char *suite)
{
    TCHECK_PRINTF(TCHECK_PREFIX "%s: %d checks, %d failed\n", suite, s_tcheck_checks, s_tcheck_fails);
    return s_tcheck_fails ? 1 : 0;
}

