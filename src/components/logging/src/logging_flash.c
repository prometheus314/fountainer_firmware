// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

/* Flash tier of the logging component (Logging_v1.md, USB milestone):
 *
 *   logstore partition (128 K, data/0x40) = 2 slots x 64 K.
 *   Each boot claims the older/acked slot (erase + header with a monotonic
 *   generation counter); the other slot holds the PREVIOUS boot's records
 *   until the server fetched and acknowledged them (log_read_prev +
 *   log_ack_prev — the ack clears a header flag without erasing).
 *
 *   Persisted: records with level <= Log_Flash_Level (default WARN) plus
 *   the boot/watchdog-diagnosis records regardless of level. The emit path
 *   only enqueues (non-blocking); a low-priority task appends record+CRC32
 *   to the slot. Full slot / full queue -> drop counter, never blocking.
 *
 *   RUNTIME-DETECTED: without the partition every entry point is a no-op
 *   (previous_boot_available = false) — the same firmware runs before and
 *   after the USB-only partition-table extension. */

#include "logging.h"

#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

static const char *TAG = "log_flash";

#define LOGF_MAGIC        0x4C4F4753u          /* "LOGS"                    */
#define LOGF_SLOT_SIZE    0x10000u             /* 64 K                      */
#define LOGF_DATA_OFF     64u                  /* records start here        */
#define LOGF_QUEUE_LEN    32
#define LOGF_READ_BLOCK   8                    /* entries per partition read (previous boot) */
#define LOGF_TASK_STACK   3072
#define LOGF_TASK_PRIO    2

typedef struct {
    uint32_t ulMagic;
    uint32_t ulBootId;
    uint32_t ulGeneration;    /* monotonic across boots (slot choice)       */
    uint32_t ulAcked;         /* 0xFFFFFFFF = pending, 0 = server acked     */
} logf_hdr_t;

typedef struct {
    log_record_t stRec;
    uint32_t     ulCrc;       /* crc32 over stRec                           */
} logf_entry_t;

/* File state: s_hQueue feeds logf_task (the only flash writer); s_ulOwnSlotOff /
 * s_ulPrevSlotOff are the byte offsets of this boot's slot and the previous
 * boot's slot inside the partition; s_ulPrevBootId / s_bPrevAvailable describe
 * the previous-boot log offered via log_read_prev until acked; s_ucFlashLevel
 * is the persist gate (DP Log_Flash_Level); s_ulDroppedFlash counts records
 * lost to a full queue, a full slot or a write error (DP Log_Dropped_Flash);
 * s_ulPending counts records handed to the queue but not yet written (drain
 * before a reboot). Both counters are touched from several tasks on both
 * cores -> atomic add/sub, never plain ++. */
static const esp_partition_t *s_pstPart;   /* NULL = tier not present      */
static QueueHandle_t s_hQueue;
static uint32_t s_ulWriteOff;              /* next entry offset (own slot) */
static uint32_t s_ulOwnSlotOff;
static uint32_t s_ulPrevSlotOff;
static uint32_t s_ulPrevBootId;
static bool     s_bPrevAvailable;
static volatile uint8_t s_ucFlashLevel = LOG_LEVEL_WARN;
static uint32_t s_ulDroppedFlash;
static uint32_t s_ulPending;

/* logging_set_flash_level — set the most verbose level persisted to flash (DP Log_Flash_Level).
 *
 * Clamped to TRACE. Independent of the RAM gate: a record must first pass
 * Log_Runtime_Level (logging_emit) before this gate is even consulted.
 * Called by: main_init and main_monitor_cycle (src/main/main.c)
 * Related: logging_flash_submit (reads s_ucFlashLevel)
 */
void logging_set_flash_level(log_level_t eLevel)
{
    if (eLevel > LOG_LEVEL_TRACE) eLevel = LOG_LEVEL_TRACE;
    s_ucFlashLevel = (uint8_t)eLevel;
}

/* logging_flash_dropped_get — records the flash tier could not persist since boot.
 *
 * Called by: main_monitor_cycle (src/main/main.c) -> DP Log_Dropped_Flash
 * Related: s_ulDroppedFlash (incremented by logging_flash_submit and logf_task)
 */
uint32_t logging_flash_dropped_get(void) { return s_ulDroppedFlash; }

/* hdr_read — read the logf_hdr_t at the start of a slot; false on a partition read error.
 *
 * Called by: logging_flash_init (slot choice), logging_ack_previous_boot
 * Calls: esp_partition_read
 */
static bool hdr_read(uint32_t ulSlotOff, logf_hdr_t *pstHdr)
{
    return esp_partition_read(s_pstPart, ulSlotOff, pstHdr,
                              sizeof(*pstHdr)) == ESP_OK;
}

/* logf_task — "log_flash" FreeRTOS task (prio 2): appends queued records to this boot's slot.
 *
 * Append task: the only flash writer. Blocks on s_hQueue, wraps each
 * log_record_t into a logf_entry_t (record + CRC32), writes it sequentially
 * behind LOGF_DATA_OFF and advances s_ulWriteOff. A full slot (64 K ≈ 740
 * entries) or a write error only bumps s_ulDroppedFlash — the RAM ring keeps
 * working. Never returns.
 * Called by: FreeRTOS (created in logging_flash_init)
 * Calls: xQueueReceive, esp_rom_crc32_le, esp_partition_write
 * Related: logging_flash_submit (producer), logging_read_previous_boot (reader
 *          of the same entry format from the other slot)
 */
static void logf_task(void *pvArg)
{
    (void)pvArg;
    logf_entry_t stEntry;
    for (;;) {
        if (xQueueReceive(s_hQueue, &stEntry.stRec, portMAX_DELAY) != pdTRUE)
            continue;
        if (s_ulWriteOff + sizeof(stEntry) > LOGF_SLOT_SIZE) {
            __atomic_fetch_add(&s_ulDroppedFlash, 1, __ATOMIC_RELAXED); /* slot full */
        } else {
            stEntry.ulCrc = esp_rom_crc32_le(0, (const uint8_t *)&stEntry.stRec,
                                             sizeof(stEntry.stRec));
            if (esp_partition_write(s_pstPart, s_ulOwnSlotOff + s_ulWriteOff,
                                    &stEntry, sizeof(stEntry)) == ESP_OK)
                s_ulWriteOff += sizeof(stEntry);
            else
                __atomic_fetch_add(&s_ulDroppedFlash, 1, __ATOMIC_RELAXED);
        }
        __atomic_fetch_sub(&s_ulPending, 1, __ATOMIC_RELEASE);
    }
}

/* logging_flash_wants — cheap gate: would this record be persisted at all?
 *
 * True only while the tier is active AND the record passes the flash level
 * (Log_Flash_Level, default WARN) or is a boot/wd-diagnosis record. The emit
 * path asks this BEFORE building the log_record_t copy, so the INFO majority
 * costs nothing on devices without the partition.
 * Called by: emit_record (logging_core.c), logging_flash_submit
 * Related: s_ucFlashLevel, LOG_EVT_BOOT / LOG_EVT_WD_BOOT_DIAG
 */
bool logging_flash_wants(uint8_t ucLevel, uint16_t usEventId)
{
    if (!s_pstPart || !s_hQueue) return false;
    return ucLevel <= s_ucFlashLevel || usEventId == LOG_EVT_BOOT ||
           usEventId == LOG_EVT_WD_BOOT_DIAG;
}

/* logging_flash_submit — non-blocking hand-off of one record to the flash writer task.
 *
 * Called by logging_emit for every record that passed the runtime gate and
 * logging_flash_wants. Non-blocking — the control paths must never wait on
 * flash. A full queue (LOGF_QUEUE_LEN) drops the record and counts it. Task
 * context only (xQueueSend with zero timeout, not the FromISR variant).
 * Called by: emit_record (logging_core.c)
 * Calls: logging_flash_wants, xQueueSend
 * Related: logf_task (consumer), logging_flash_drain (s_ulPending)
 */
void logging_flash_submit(const log_record_t *pstRec)
{
    if (!logging_flash_wants(pstRec->ucLevel, pstRec->usEventId)) return;
    __atomic_fetch_add(&s_ulPending, 1, __ATOMIC_ACQUIRE);
    if (xQueueSend(s_hQueue, pstRec, 0) != pdTRUE) {
        __atomic_fetch_sub(&s_ulPending, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s_ulDroppedFlash, 1, __ATOMIC_RELAXED);
    }
}

/* logging_flash_drain — wait (bounded) until the writer task has persisted every queued record.
 *
 * Polls s_ulPending every 5 ms for at most ulTimeoutMs; returns true when the
 * queue ran empty (or the tier is inactive). Meant for the moment before
 * esp_restart(): without it the records of the teardown phase ("rebooting
 * now", WLAN disconnect, WD reboot) stay in the queue and vanish uncounted.
 * Must not be called from logf_task itself. Task context only (vTaskDelay).
 * Called by: logging_flush (logging_core.c) <- reboot_task (core/system.c),
 *            log_command_handle Log_Command=3 (network/task_com.c)
 * Related: logging_flash_submit (producer), logf_task (consumer)
 */
bool logging_flash_drain(uint32_t ulTimeoutMs)
{
    if (!s_pstPart || !s_hQueue) return true;
    TickType_t xDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(ulTimeoutMs);
    while (__atomic_load_n(&s_ulPending, __ATOMIC_ACQUIRE) != 0) {
        if ((int32_t)(xDeadline - xTaskGetTickCount()) <= 0) return false;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return true;
}

/* logging_flash_init — detect the logstore partition, claim this boot's slot, start the writer.
 *
 * Slot choice (2 x 64 K): an invalid slot first, then the slot the server
 * already acked, else the OLDER generation. The other slot becomes the
 * "previous boot" source if it is valid, still unacked and carries a
 * different boot_id. The own slot is erased and gets a header with
 * generation = max(existing) + 1; then the queue + logf_task are created.
 * Any failure deactivates the tier (s_pstPart = NULL) — never fatal for the
 * device. Without the partition (older partition tables) it just logs.
 * Called by: main_init (src/main/main.c), after logging_init_early + event manager
 * Calls: esp_partition_find_first, logging_stats_get, hdr_read,
 *        esp_partition_erase_range/write, xQueueCreate, xTaskCreate
 * Related: logging_previous_boot_available, logging_ack_previous_boot, logf_hdr_t
 */
void logging_flash_init(void)
{
    s_pstPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40,
                                         "logstore");
    if (!s_pstPart) {
        ESP_LOGI(TAG, "no logstore partition — flash tier inactive");
        return;
    }

    log_stats_t stStats;
    logging_stats_get(&stStats);           /* current boot_id */

    /* Slot choice: prefer an invalid or acked slot; otherwise overwrite the
     * OLDER generation (its boot was already fetchable last time). */
    logf_hdr_t astHdr[2];
    bool abValid[2];
    for (int i = 0; i < 2; i++) {
        abValid[i] = hdr_read(i * LOGF_SLOT_SIZE, &astHdr[i]) &&
                     astHdr[i].ulMagic == LOGF_MAGIC;
    }
    int slOwn;
    if      (!abValid[0]) slOwn = 0;
    else if (!abValid[1]) slOwn = 1;
    else if (astHdr[0].ulAcked == 0 && astHdr[1].ulAcked != 0) slOwn = 0;
    else if (astHdr[1].ulAcked == 0 && astHdr[0].ulAcked != 0) slOwn = 1;
    else slOwn = (astHdr[0].ulGeneration <= astHdr[1].ulGeneration) ? 0 : 1;

    int slPrev = 1 - slOwn;
    s_ulOwnSlotOff  = (uint32_t)slOwn  * LOGF_SLOT_SIZE;
    s_ulPrevSlotOff = (uint32_t)slPrev * LOGF_SLOT_SIZE;
    s_bPrevAvailable = abValid[slPrev] && astHdr[slPrev].ulAcked != 0 &&
                       astHdr[slPrev].ulBootId != stStats.ulBootId;
    s_ulPrevBootId   = abValid[slPrev] ? astHdr[slPrev].ulBootId : 0;

    uint32_t ulGen = 1;
    if (abValid[0] && astHdr[0].ulGeneration >= ulGen) ulGen = astHdr[0].ulGeneration + 1;
    if (abValid[1] && astHdr[1].ulGeneration >= ulGen) ulGen = astHdr[1].ulGeneration + 1;

    if (esp_partition_erase_range(s_pstPart, s_ulOwnSlotOff,
                                  LOGF_SLOT_SIZE) != ESP_OK) {
        ESP_LOGE(TAG, "slot erase failed — flash tier inactive");
        s_pstPart = NULL;
        return;
    }
    logf_hdr_t stOwn = { .ulMagic = LOGF_MAGIC, .ulBootId = stStats.ulBootId,
                         .ulGeneration = ulGen, .ulAcked = 0xFFFFFFFFu };
    if (esp_partition_write(s_pstPart, s_ulOwnSlotOff, &stOwn,
                            sizeof(stOwn)) != ESP_OK) {
        ESP_LOGE(TAG, "slot header write failed — flash tier inactive");
        s_pstPart = NULL;
        return;
    }
    s_ulWriteOff = LOGF_DATA_OFF;

    s_hQueue = xQueueCreate(LOGF_QUEUE_LEN, sizeof(log_record_t));
    if (!s_hQueue || xTaskCreate(logf_task, "log_flash", LOGF_TASK_STACK,
                                 NULL, LOGF_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "queue/task setup failed — flash tier inactive");
        s_pstPart = NULL;
        return;
    }
    ESP_LOGI(TAG, "active: slot %d gen %u; previous boot %s (boot_id %u)",
             slOwn, (unsigned)ulGen,
             s_bPrevAvailable ? "AVAILABLE" : "none",
             (unsigned)s_ulPrevBootId);
}

/* ---- previous-boot access (log_read_prev / log_ack_prev) ----------------- */

/* logging_previous_boot_available — is an unacked previous-boot log on offer (and its boot_id)?
 *
 * Decided once in logging_flash_init; turns false after a successful ack.
 * *pulBootId receives 0 when nothing is available.
 * Called by: main_monitor_cycle (DP Log_Prev_Boot_Available), task_com_fill_log_batch
 *            (log_read_prev reply fields boot_id/available)
 * Related: logging_read_previous_boot, logging_ack_previous_boot
 */
bool logging_previous_boot_available(uint32_t *pulBootId)
{
    if (pulBootId) *pulBootId = s_bPrevAvailable ? s_ulPrevBootId : 0;
    return s_bPrevAvailable;
}

/* logging_read_previous_boot — copy up to szMax records of the previous boot's slot.
 *
 * Walks the previous slot from LOGF_DATA_OFF in blocks of LOGF_READ_BLOCK
 * entries (one esp_partition_read per block instead of per 88-B entry); the
 * first CRC mismatch (erased area or damage) ends the scan. Only records with
 * seq > ulSinceSeq are copied — the entries were written in seq order, so a
 * client repeats log_read_prev with since_seq = last "s" until no record
 * comes back and thereby reads the whole slot (~740 entries) in 128-record
 * batches; without the cursor only the first batch was ever reachable.
 * Level filter as in logging_read_since (OFF = no filter). Reads flash
 * synchronously (ms range) — called from the protocol task, not from control
 * loops. Returns 0 while nothing is available or the scratch block cannot be
 * allocated.
 * Called by: task_com_fill_log_batch (prev_boot = true, log_read_prev)
 * Calls: esp_partition_read, esp_rom_crc32_le
 * Related: logf_task (writer of this format), logging_ack_previous_boot
 */
size_t logging_read_previous_boot(uint32_t ulSinceSeq, log_level_t eMinLevel,
                                  log_record_t *pstOut, size_t szMax)
{
    if (!s_bPrevAvailable || !s_pstPart || !pstOut || !szMax) return 0;
    if (eMinLevel == LOG_LEVEL_OFF) eMinLevel = LOG_LEVEL_TRACE;

    logf_entry_t *pstBlock = malloc(LOGF_READ_BLOCK * sizeof(*pstBlock));
    if (!pstBlock) return 0;

    size_t szN = 0;
    bool bEnd = false;
    for (uint32_t ulOff = LOGF_DATA_OFF;
         !bEnd && ulOff + sizeof(logf_entry_t) <= LOGF_SLOT_SIZE && szN < szMax;
         ulOff += LOGF_READ_BLOCK * sizeof(logf_entry_t)) {
        size_t szCnt = (LOGF_SLOT_SIZE - ulOff) / sizeof(logf_entry_t);
        if (szCnt > LOGF_READ_BLOCK) szCnt = LOGF_READ_BLOCK;
        if (esp_partition_read(s_pstPart, s_ulPrevSlotOff + ulOff, pstBlock,
                               szCnt * sizeof(*pstBlock)) != ESP_OK)
            break;
        for (size_t i = 0; i < szCnt && szN < szMax; i++) {
            const logf_entry_t *pstEntry = &pstBlock[i];
            if (pstEntry->ulCrc != esp_rom_crc32_le(0, (const uint8_t *)&pstEntry->stRec,
                                                    sizeof(pstEntry->stRec))) {
                bEnd = true;                /* end of valid data (or damage) */
                break;
            }
            if (pstEntry->stRec.ulSeq <= ulSinceSeq) continue;   /* cursor */
            if (pstEntry->stRec.ucLevel > (uint8_t)eMinLevel) continue;
            pstOut[szN++] = pstEntry->stRec;
        }
    }
    free(pstBlock);
    return szN;
}

/* logging_ack_previous_boot — server acked the previous-boot log; mark its slot reclaimable.
 *
 * ulBootId must match the offered boot_id (0 = "whatever is offered", used
 * by Log_Command=2). Flips the header's ulAcked word 0xFFFFFFFF -> 0 in place
 * (NOR bits only go 1 -> 0, so no erase is needed) and withdraws the offer.
 * Returns false when nothing is offered, the id mismatches or flash I/O fails.
 * Called by: task_com_log_ack_prev (log_ack_prev message), log_command_handle
 *            (network/task_com.c, Log_Command=2)
 * Calls: hdr_read, esp_partition_write
 * Related: logging_flash_init (prefers an acked slot next boot)
 */
bool logging_ack_previous_boot(uint32_t ulBootId)
{
    if (!s_bPrevAvailable || !s_pstPart) return false;
    if (ulBootId != 0 && ulBootId != s_ulPrevBootId) return false;

    /* NOR flash: the ack flag flips 1 -> 0 without an erase. */
    logf_hdr_t stHdr;
    if (!hdr_read(s_ulPrevSlotOff, &stHdr)) return false;
    stHdr.ulAcked = 0;
    if (esp_partition_write(s_pstPart, s_ulPrevSlotOff, &stHdr,
                            sizeof(stHdr)) != ESP_OK)
        return false;
    s_bPrevAvailable = false;
    ESP_LOGI(TAG, "previous boot %u acked — slot reclaimable",
             (unsigned)s_ulPrevBootId);
    return true;
}
