// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test of src/core/debug.c (the logging() facade): level gate, mapping of
 * the legacy levels onto the structured ring levels, "tag: text" truncation
 * of the ring record, suppression of the console line when the ring drops a
 * repeat, console line format with and without the source location, bounded
 * formatting of an over-long message.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "tcheck.h"
#include "debug.h"
#include "logging.h"

/* ---- structured ring stub ---------------------------------------------- */
static struct {
    bool        bEnabled, bEmitRet;
    int         slEmits, slGateCalls;
    log_level_t eLastLvl, eLastGate;
    uint8_t     ucMod; uint16_t usEv; uint8_t ucArgc;
    char        strText[128];
} s;

bool logging_is_enabled_fast(log_level_t e) { s.slGateCalls++; s.eLastGate = e; return s.bEnabled; }
bool logging_emit(log_level_t e, uint8_t mod, uint16_t ev, const int32_t *args, uint8_t argc, const char *txt)
{
    (void)args;
    s.slEmits++; s.eLastLvl = e; s.ucMod = mod; s.usEv = ev; s.ucArgc = argc;
    snprintf(s.strText, sizeof s.strText, "%s", txt ? txt : "");
    return s.bEmitRet;
}

/* ---- console capture: stdout is redirected into a memory stream --------- */
static char  *s_pcBuf; static size_t s_szBuf;
static FILE  *s_pstReal, *s_pstMem;
static void cap_begin(void)
{
    fflush(stdout);
    s_pstReal = stdout;
    s_pstMem = open_memstream(&s_pcBuf, &s_szBuf);
    stdout = s_pstMem;
}
static const char *cap_end(void)
{
    static char acOut[1024];
    fflush(stdout);
    stdout = s_pstReal;
    fclose(s_pstMem);
    snprintf(acOut, sizeof acOut, "%s", s_pcBuf ? s_pcBuf : "");
    free(s_pcBuf); s_pcBuf = NULL;
    return acOut;
}

int main(void)
{
    const char *o;
    s.bEnabled = true; s.bEmitRet = true;

    cap_begin();
    bool bInit = debug_init(DBG_LVL_VERBOSE);
    o = cap_end();
    TCHECK(bInit && !strcmp(o, "[L3][debug] init, level=1\n"), "debug_init prints the first line: %s", o);

    /* level map + console format */
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "pump", NULL, 0, "value %d", 42); o = cap_end();
    TCHECK(!strcmp(o, "[L3][pump] value 42\n"), "console line without location: %s", o);
    TCHECK(s.eLastLvl == LOG_LEVEL_INFO && s.eLastGate == LOG_LEVEL_INFO && s.ucMod == LOG_MOD_APP &&
           s.usEv == LOG_EVT_TEXT && s.ucArgc == 0, "LOW -> INFO, LOG_MOD_APP / LOG_EVT_TEXT, no args");
    TCHECK(!strcmp(s.strText, "pump: value 42"), "ring text is 'tag: msg': %s", s.strText);

    cap_begin(); logging_output(LOG_TARGET_LOCAL, DBG_LVL_MEDIUM, "t", NULL, 0, "m"); o = cap_end();
    TCHECK(s.eLastLvl == LOG_LEVEL_DEBUG && !strcmp(o, "[L2][t] m\n"), "MEDIUM -> DEBUG");
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_VERBOSE, "t", NULL, 0, "v"); o = cap_end();
    TCHECK(s.eLastLvl == LOG_LEVEL_TRACE && !strcmp(o, "[L1][t] v\n"), "VERBOSE -> TRACE");
    cap_begin(); logging_output(LOG_TARGET_AUTO, (debug_level_t)9, "t", NULL, 0, "x"); o = cap_end();
    TCHECK(s.eLastLvl == LOG_LEVEL_INFO && !strcmp(o, "[L9][t] x\n"), "unknown level -> INFO, still printed");

    /* source location: basename only */
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "hal", "src/device/hal.c", 77, "x=%s", "y"); o = cap_end();
    TCHECK(!strcmp(o, "[L3][hal][hal.c:77] x=y\n"), "location: basename and line: %s", o);
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "hal", "hal.c", 5, "z"); o = cap_end();
    TCHECK(!strcmp(o, "[L3][hal][hal.c:5] z\n"), "location without a directory part");

    /* ring record truncation: tag <= 14, message <= 31 characters */
    cap_begin();
    logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "a_very_long_module_tag", NULL, 0,
                   "0123456789012345678901234567890123456789");
    o = cap_end();
    TCHECK(!strcmp(s.strText, "a_very_long_mo: 0123456789012345678901234567890"), "ring text truncated: %s", s.strText);
    TCHECK(strlen(s.strText) < LOG_MAX_TEXT, "ring text fits LOG_MAX_TEXT (%u)", (unsigned)strlen(s.strText));
    TCHECK(strstr(o, "[a_very_long_module_tag] 0123456789012345678901234567890123456789\n") != NULL,
           "console keeps the full tag and message");

    /* over-long message: bounded to the 256-byte buffer, still terminated */
    char acBig[600];
    memset(acBig, 'A', sizeof acBig - 1); acBig[sizeof acBig - 1] = '\0';
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "big", NULL, 0, "%s", acBig); o = cap_end();
    TCHECK(strlen(o) == strlen("[L3][big] ") + 255 + 1 && o[strlen(o) - 1] == '\n',
           "600-byte message cut to 255 characters (%u)", (unsigned)strlen(o));

    /* threshold: messages below it produce nothing at all */
    cap_begin(); debug_init(DBG_LVL_LOW); (void)cap_end();
    int e0 = s.slEmits, g0 = s.slGateCalls;
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_MEDIUM, "t", NULL, 0, "hidden"); o = cap_end();
    TCHECK(o[0] == '\0' && s.slEmits == e0 && s.slGateCalls == g0, "below the threshold: no console, no ring");
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "t", NULL, 0, "shown"); o = cap_end();
    TCHECK(!strcmp(o, "[L3][t] shown\n") && s.slEmits == e0 + 1, "at the threshold: shown");
    cap_begin(); debug_init(DBG_LVL_VERBOSE); (void)cap_end();

    /* ring disabled for this level: console only */
    s.bEnabled = false; e0 = s.slEmits;
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "t", NULL, 0, "console only"); o = cap_end();
    TCHECK(!strcmp(o, "[L3][t] console only\n") && s.slEmits == e0, "ring gate closed: console line, no emit");

    /* ring dropped the record as a repeat: the console stays quiet too */
    s.bEnabled = true; s.bEmitRet = false; e0 = s.slEmits;
    cap_begin(); logging_output(LOG_TARGET_AUTO, DBG_LVL_LOW, "t", NULL, 0, "repeat"); o = cap_end();
    TCHECK(o[0] == '\0' && s.slEmits == e0 + 1, "repeat dropped by the ring: no console line");

    return tcheck_summary("debug");
}
