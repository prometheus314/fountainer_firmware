// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

#include "logging.h"
#include "log_repeat.h"
#include "log_ring.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "esp_random.h"

/* Module overview — logging_core.c
 *
 * RAM tier of the structured logging component (Logging_v1.md): the emit
 * path (level gate -> log_ring_push under a portMUX critical section ->
 * non-blocking hand-off to the flash tier), the since_seq reader used by the
 * log_read/log_batch protocol pair and the runtime switches fed from the
 * Log_* datapoints. Owns the boot_id (random per boot, 0 reserved).
 *
 * Producers: logging() facade (core/debug.c), logging_bridge.c (events +
 * captured ESP-IDF lines), LOG_EMITx macros all over the firmware.
 * Consumers: task_com_fill_log_batch (network/task_com.c; cloud + local
 * maintenance session), main_monitor_cycle (stats -> Log_* DPs).
 * Locking: s_xLock (spinlock) — emit may run on both cores and from any task;
 * never from an ISR (esp_random / esp_timer are task-level APIs).
 */

/* Statischer Byte-Ring (logger_datenstruktuer.md): variabel lange Records
 * statt fester 84-B-Slots — im 16-KiB-Budget (vorher 32 KiB) passen
 * damit grob 350–550 Records statt 195. boot_id ist Ring-Metadatum, nicht Teil des
 * Records (Entwurf §27); nach aussen bleibt log_record_t der Copy-out-Typ,
 * damit Flash-Format und Protokoll byteidentisch bleiben. */
_Static_assert(LOG_RING_BYTES <= 0xFF00, "log ring offsets are u16");
_Static_assert(LOG_RING_MAX_TEXT + 1 == sizeof(((log_record_t *)0)->strText),
               "ring text must round-trip into log_record_t");

/* s_aucRingBuf: 16 KiB static ring storage; s_stRing: its bookkeeping (log_ring.c);
 * s_ulBootId: random per boot, reported as boot_id in every log/history batch. */
static uint8_t    s_aucRingBuf[LOG_RING_BYTES];
static log_ring_t s_stRing;
static log_repeat_t s_stRepeat;        /* repeat suppression (log_repeat.h) */
static uint32_t   s_ulBootId;

/* Config flags read in the hot gate — plain loads, changed rarely. */
static volatile bool    s_bEnabled = true;
static volatile uint8_t s_ucRuntimeLevel = LOG_LEVEL_INFO;

/* Short critical section around ring state (emit may run on both cores). */
static portMUX_TYPE s_xLock = portMUX_INITIALIZER_UNLOCKED;

/* logging_init_early — create the boot_id and bind the static ring; first init step of main.
 *
 * Must run before any logging()/LOG_EMIT call (main_init calls it before
 * debug_init). boot_id 0 is reserved for "unknown" on the wire, so a random 0
 * is bumped to 1. Does not touch NVS/flash (the flash tier comes later via
 * logging_flash_init once the partition table is known).
 * Called by: main_init (src/main/main.c)
 * Calls: esp_random, log_ring_init
 * Related: s_ulBootId -> log_stats_t.ulBootId, logging_flash_init (uses the boot_id)
 */
void logging_init_early(void)
{
    s_ulBootId = esp_random();
    if (s_ulBootId == 0) s_ulBootId = 1;   /* 0 is "unknown" on the wire */
    log_ring_init(&s_stRing, s_aucRingBuf, (uint16_t)LOG_RING_BYTES);
}

/* logging_is_enabled_fast — cheap store-gate: would a record of this level be kept?
 *
 * Plain loads of two volatile flags, no lock — meant to be evaluated BEFORE
 * callers build args/text (LOG_EMITx macros do exactly that). Levels are
 * ordered ERROR(1) < WARN < INFO < DEBUG < TRACE(5): a record passes when its
 * level is <= Log_Runtime_Level and logging is enabled; LOG_LEVEL_OFF never.
 * Called by: logging_emit, LOG_EMIT0/2/4 macros, logging_output (core/debug.c),
 *            bridge_cb + esp_log_capture (logging_bridge.c)
 * Related: logging_set_enabled, logging_set_runtime_level (DPs Log_Enabled,
 *          Log_Runtime_Level applied in main_monitor_cycle)
 */
bool logging_is_enabled_fast(log_level_t eLevel)
{
    /* STORE-GATE (reaktiviert 23.08.): Log_Runtime_Level begrenzt wieder,
     * was in den RAM-Ring gespeichert wird (Default INFO). Hintergrund: die
     * 16.08.-Vollerfassung (alle Level) erzeugte ~16 Records/s — der Ring
     * (~800 Records) lief zwischen den 60-s-Server-Polls permanent ueber,
     * 14-95 %% der Records gingen als Luecken verloren (Log_Dropped in
     * Millionenhoehe). DEBUG/TRACE bleiben ABRUFBAR: zur Laufzeit
     * Log_Runtime_Level per dp_write auf 4/5 stellen, dann wird wieder
     * alles gespeichert. */
    return s_bEnabled && eLevel != LOG_LEVEL_OFF &&
           (uint8_t)eLevel <= s_ucRuntimeLevel;
}

/* emit_record — the unfiltered append: ring push under the spinlock, then
 * the flash tier. Shared by logging_emit and the repeat summaries. The
 * log_record_t copy for the flash tier is only built when
 * logging_flash_wants says the record would be persisted (no partition /
 * INFO below Log_Flash_Level = the common case costs nothing).
 * Called by: logging_emit, emit_summary
 * Calls: log_ring_push, logging_flash_wants, logging_flash_submit
 */
static void emit_record(log_level_t eLevel, uint8_t ucModuleId, uint16_t usEventId,
                        const int32_t *pslArgs, uint8_t ucArgc, const char *pstrText,
                        uint32_t ulUptimeMs)
{
    portENTER_CRITICAL(&s_xLock);
    uint32_t ulSeq = log_ring_push(&s_stRing, (uint8_t)eLevel, ucModuleId,
                                   usEventId, ulUptimeMs, pslArgs, ucArgc,
                                   pstrText);
    portEXIT_CRITICAL(&s_xLock);

    /* Flash tier (non-blocking enqueue) — unveraendertes logf_entry_t-Format,
     * eigener Level-Filter; die Kopie nur bauen, wenn sie gebraucht wird. */
    if (!logging_flash_wants((uint8_t)eLevel, usEventId)) return;
    log_record_t stRec;
    memset(&stRec, 0, sizeof(stRec));
    stRec.ulSeq      = ulSeq;
    stRec.ulBootId   = s_ulBootId;
    stRec.ulUptimeMs = ulUptimeMs;
    stRec.usEventId  = usEventId;
    stRec.ucModuleId = ucModuleId;
    stRec.ucLevel    = (uint8_t)eLevel;
    stRec.ucArgc     = ucArgc;
    if (pslArgs && ucArgc)
        memcpy(stRec.aslArgs, pslArgs, ucArgc * sizeof(int32_t));
    if (pstrText)
        strlcpy(stRec.strText, pstrText, sizeof(stRec.strText));
    logging_flash_submit(&stRec);
}

/* emit_summary — one LOG_EVT_REPEAT record for a suppressed run: level and
 * module of the original, args = (dropped count, span in s), text = head of
 * the original text.
 * Called by: logging_emit, logging_housekeeping
 * Calls: emit_record
 */
static void emit_summary(const log_repeat_summary_t *pstSum, uint32_t ulUptimeMs)
{
    int32_t aslArgs[2] = { (int32_t)pstSum->count, (int32_t)(pstSum->span_ms / 1000u) };
    char strText[LOG_MAX_TEXT];
    snprintf(strText, sizeof strText, "x%lu: %.30s",
             (unsigned long)pstSum->count, pstSum->text);
    emit_record((log_level_t)pstSum->level, pstSum->module, LOG_EVT_REPEAT,
                aslArgs, 2, strText, ulUptimeMs);
}

/* logging_emit — public append with repeat suppression (log_repeat.h).
 *
 * The repeat table is consulted under the ring spinlock (a few compares and
 * an FNV hash of <= 64 bytes); a pending summary of a finished run is
 * emitted BEFORE the current record so the sequence stays causal. Returns
 * false when the record was dropped (level gate or repeat), see header.
 * Called by: LOG_EMITx macros, logging_output (debug.c), bridges
 * Calls: log_repeat_check, emit_summary, emit_record
 */
bool logging_emit(log_level_t eLevel, uint8_t ucModuleId, uint16_t usEventId,
                  const int32_t *pslArgs, uint8_t ucArgc, const char *pstrText)
{
    if (!logging_is_enabled_fast(eLevel)) return false;
    if (ucArgc > LOG_MAX_ARGS) ucArgc = LOG_MAX_ARGS;

    uint32_t ulUptimeMs = (uint32_t)(esp_timer_get_time() / 1000ULL);

    log_repeat_summary_t stSum;
    portENTER_CRITICAL(&s_xLock);
    bool bPass = log_repeat_check(&s_stRepeat, ulUptimeMs, (uint8_t)eLevel, ucModuleId,
                                  usEventId, pslArgs, ucArgc, pstrText, &stSum);
    portEXIT_CRITICAL(&s_xLock);

    if (stSum.pending) emit_summary(&stSum, ulUptimeMs);
    if (!bPass) return false;
    emit_record(eLevel, ucModuleId, usEventId, pslArgs, ucArgc, pstrText, ulUptimeMs);
    return true;
}

/* flush_repeats — emit the summaries of expired (bAll = false) or ALL open
 * (bAll = true) repeat runs; one slot per lock hold.
 * Called by: logging_housekeeping, logging_flush
 * Calls: log_repeat_flush_expired / log_repeat_flush_all, emit_summary
 */
static void flush_repeats(bool bAll)
{
    uint32_t ulUptimeMs = (uint32_t)(esp_timer_get_time() / 1000ULL);
    for (int i = 0; i < (int)LOG_REPEAT_SLOTS; i++) {
        log_repeat_summary_t stSum;
        portENTER_CRITICAL(&s_xLock);
        bool bMore = bAll ? log_repeat_flush_all(&s_stRepeat, ulUptimeMs, &stSum)
                          : log_repeat_flush_expired(&s_stRepeat, ulUptimeMs, &stSum);
        portEXIT_CRITICAL(&s_xLock);
        if (!bMore) break;
        emit_summary(&stSum, ulUptimeMs);
    }
}

/* logging_housekeeping — flush repeat runs whose window expired quietly.
 * Called by: main_monitor_cycle (5 s)
 * Calls: flush_repeats
 */
void logging_housekeeping(void) { flush_repeats(false); }

/* logging_flush — close every repeat run and wait for the flash writer (pre-reboot).
 *
 * Without this a reboot inside the 60-s window (fault flood -> WD escalation
 * -> reboot) lost up to 60 s of suppressed repeats per slot without a trace,
 * and the teardown records still sat in the flash queue. After the summaries
 * are emitted the flash tier gets ulTimeoutMs to drain; a timeout is not
 * fatal (the RAM ring is gone anyway).
 * Called by: reboot_task (core/system.c) after the pre-reboot hook,
 *            log_command_handle Log_Command=3 (network/task_com.c)
 * Calls: flush_repeats, logging_flash_drain
 */
void logging_flush(uint32_t ulTimeoutMs)
{
    flush_repeats(true);
    (void)logging_flash_drain(ulTimeoutMs);
}

/* stats_fill_locked — copy the ring bookkeeping into a log_stats_t; caller holds s_xLock.
 *
 * ulDropped = records evicted since boot (ring `overwritten`),
 * ulFirstSeqAvailable = oldest seq still readable (overflow detection on the
 * server side: since_seq + 1 < first -> "overflow").
 * Called by: logging_read_since, logging_stats_get
 * Calls: log_ring_next_seq, log_ring_overwritten, log_ring_first_seq
 * Related: DPs Log_Next_Seq / Log_Dropped (main_monitor_cycle)
 */
static void stats_fill_locked(log_stats_t *pstStats)
{
    pstStats->ulBootId  = s_ulBootId;
    pstStats->ulNextSeq = log_ring_next_seq(&s_stRing);
    pstStats->ulDropped = log_ring_overwritten(&s_stRing);
    pstStats->ulFirstSeqAvailable = log_ring_first_seq(&s_stRing);
}

/* logging_read_since — copy up to szMax records with seq > ulSinceSeq (oldest first).
 *
 * Non-destructive cursor read for log_read: seeks by header jumps, then
 * decodes and filters by level (eMinLevel is a "most verbose level to
 * include"; LOG_LEVEL_OFF = no filter). Records are copied out as
 * log_record_t (boot_id stamped from s_ulBootId) so the caller can serialise
 * after the lock is released. The whole copy runs inside the critical
 * section — keep szMax moderate (task_com caps at 128). With pstOut NULL or
 * szMax 0 only the stats are returned.
 * Called by: task_com_fill_log_batch (network/task_com.c)
 * Calls: log_ring_iter_begin/seek/next, stats_fill_locked
 * Related: logging_read_previous_boot (flash-tier counterpart)
 */
size_t logging_read_since(uint32_t ulSinceSeq, log_level_t eMinLevel,
                          log_record_t *pstOut, size_t szMax,
                          log_stats_t *pstStats)
{
    if (!pstOut || szMax == 0) {
        if (pstStats) logging_stats_get(pstStats);
        return 0;
    }
    if (eMinLevel == LOG_LEVEL_OFF) eMinLevel = LOG_LEVEL_TRACE; /* no filter */

    size_t szCopied = 0;
    portENTER_CRITICAL(&s_xLock);
    log_ring_iter_t stIt;
    log_ring_view_t stView;
    log_ring_iter_begin(&s_stRing, &stIt);
    log_ring_iter_seek(&stIt, ulSinceSeq);      /* Header-Spruenge, billig */
    while (szCopied < szMax && log_ring_iter_next(&stIt, &stView)) {
        if (stView.level > (uint8_t)eMinLevel) continue;
        log_record_t *pstRec = &pstOut[szCopied++];
        memset(pstRec, 0, sizeof(*pstRec));
        pstRec->ulSeq      = stView.seq;
        pstRec->ulBootId   = s_ulBootId;
        pstRec->ulUptimeMs = stView.uptime_ms;
        pstRec->usEventId  = stView.event_id;
        pstRec->ucModuleId = stView.module;
        pstRec->ucLevel    = stView.level;
        pstRec->ucArgc     = stView.argc;
        memcpy(pstRec->aslArgs, stView.args,
               stView.argc * sizeof(int32_t));
        strlcpy(pstRec->strText, stView.text, sizeof(pstRec->strText));
    }
    if (pstStats) stats_fill_locked(pstStats);
    portEXIT_CRITICAL(&s_xLock);
    return szCopied;
}

/* logging_stats_get — consistent snapshot of boot_id / seq window / drop counter.
 *
 * Called by: main_monitor_cycle (DPs Log_Next_Seq, Log_Dropped), task_com_fill_log_batch
 *            and task_com_fill_history_batch (boot_id), logging_flash_init
 * Calls: stats_fill_locked under s_xLock
 */
void logging_stats_get(log_stats_t *pstStats)
{
    if (!pstStats) return;
    portENTER_CRITICAL(&s_xLock);
    stats_fill_locked(pstStats);
    portEXIT_CRITICAL(&s_xLock);
}

/* logging_clear_runtime — discard the RAM ring content (Log_Command = 1).
 *
 * Sequence numbers keep counting, so the server's cursor stays valid and the
 * cleared range shows up as a gap. The flash tier is untouched.
 * Called by: log_command_handle (network/task_com.c) on dp_write Log_Command=1
 * Calls: log_ring_clear under s_xLock
 */
void logging_clear_runtime(void)
{
    portENTER_CRITICAL(&s_xLock);
    log_ring_clear(&s_stRing);  /* seq keeps counting — the server sees the gap */
    portEXIT_CRITICAL(&s_xLock);
}

/* logging_set_enabled — master switch of the store gate (DP Log_Enabled).
 *
 * Called by: main_init and main_monitor_cycle (src/main/main.c), every 5 s from the DP
 * Related: logging_is_enabled_fast
 */
void logging_set_enabled(bool bEnabled)          { s_bEnabled = bEnabled; }

/* logging_set_runtime_level — set the most verbose level stored in the RAM ring.
 *
 * Clamped to LOG_LEVEL_TRACE. Applied from DP Log_Runtime_Level (default
 * INFO); raise to 4/5 at runtime via dp_write to capture DEBUG/TRACE.
 * Called by: main_init and main_monitor_cycle (src/main/main.c)
 * Related: logging_is_enabled_fast, logging_set_flash_level (separate flash gate)
 */
void logging_set_runtime_level(log_level_t eLevel)
{
    /* Steuert wieder das STORE-GATE des RAM-Rings (Records mit Level oberhalb
     * werden nicht gespeichert) — s. logging_is_enabled_fast. */
    if (eLevel > LOG_LEVEL_TRACE) eLevel = LOG_LEVEL_TRACE;
    s_ucRuntimeLevel = (uint8_t)eLevel;
}

/* The flash tier (previous-boot slot, ack, level) lives in logging_flash.c. */
