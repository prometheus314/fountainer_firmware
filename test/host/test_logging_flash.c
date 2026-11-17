// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the flash tier of the logging component
 * (src/components/logging/src/logging_flash.c with the real logging core)
 * on a RAM partition with NOR semantics. A "boot" is logging_init_early()
 * with a new boot id followed by logging_flash_init(); the partition
 * content survives, the writer task is run explicitly with writer_run().
 *
 * Covers: runtime detection, slot choice and generation over several
 * boots, persist gate, queue limit and drop counter, record format with
 * CRC, drain, previous-boot read (cursor, filter, paging, damage),
 * acknowledge, full slot and flash error paths.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "logging.h"
#include "tcheck.h"

#define SLOT      0x10000u
#define DATA_OFF  64u
#define MAGIC     0x4C4F4753u
#define QUEUE_LEN 32

/* On-flash layout as documented in logging_flash.c. */
typedef struct { uint32_t magic, boot_id, generation, acked; } hdr_t;
typedef struct { log_record_t rec; uint32_t crc; } entry_t;
#define ENTRIES_PER_SLOT ((SLOT - DATA_OFF) / sizeof(entry_t))

static log_record_t s_ast[1024];

static hdr_t hdr(int slot)
{
    hdr_t h;
    memcpy(&h, g_mock_part.flash + (size_t)slot * SLOT, sizeof h);
    return h;
}
static entry_t entry(int slot, unsigned idx)
{
    entry_t e;
    memcpy(&e, g_mock_part.flash + (size_t)slot * SLOT + DATA_OFF + idx * sizeof e, sizeof e);
    return e;
}
static void boot(uint32_t ulBootId)
{
    g_mock_random = ulBootId;
    logging_init_early();
    logging_flash_init();
}
static void writer_run(void) { mock_task_run(mock_task_find("log_flash")); }

static uint32_t s_ulUnique;
/* One distinct record through the normal emit path. */
static bool emit(log_level_t eLevel, uint16_t usEvent, const char *pcText)
{
    int32_t a[2] = { (int32_t)++s_ulUnique, 7 };
    return logging_emit(eLevel, LOG_MOD_APP, usEvent, a, 2, pcText);
}

static void suite_absent(void)
{
    uint32_t ulId = 55;
    mock_part_reset(false, 2 * SLOT, 0x40, "logstore");
    boot(0x100);
    TCHECK(mock_task_find("log_flash") == NULL, "no partition: no writer task");
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "no partition: nothing wanted");
    TCHECK(emit(LOG_LEVEL_ERROR, LOG_EVT_FATAL, "x"), "RAM logging works without the flash tier");
    TCHECK(logging_flash_drain(1000), "no partition: drain returns true at once");
    TCHECK(!logging_previous_boot_available(&ulId) && ulId == 0, "no partition: no previous boot, id 0");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 10) == 0, "no partition: nothing to read");
    TCHECK(!logging_ack_previous_boot(0), "no partition: ack refused");
    TCHECK(logging_flash_dropped_get() == 0, "no partition: no drops counted");

    /* A partition of another subtype / label is not the logstore. */
    mock_part_reset(true, 2 * SLOT, 0x41, "logstore");
    boot(0x101);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "wrong subtype: tier inactive");
    mock_part_reset(true, 2 * SLOT, 0x40, "other");
    boot(0x102);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "wrong label: tier inactive");
}

static void suite_first_boot(void)
{
    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    boot(0xA);
    hdr_t h = hdr(0);
    TCHECK(h.magic == MAGIC && h.boot_id == 0xA && h.generation == 1 && h.acked == 0xFFFFFFFFu,
           "blank partition: slot 0 claimed, generation 1, not acked");
    TCHECK(hdr(1).magic == 0xFFFFFFFFu, "slot 1 left erased");
    TaskHandle_t hW = mock_task_find("log_flash");
    TCHECK(hW && hW->prio == 2, "writer task log_flash, prio 2");
    TCHECK(!logging_previous_boot_available(NULL), "first boot: no previous log");

    /* Persist gate (default WARN) + the always-persisted boot records. */
    TCHECK(logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_TEXT) && logging_flash_wants(LOG_LEVEL_WARN, LOG_EVT_TEXT),
           "ERROR and WARN are persisted by default");
    TCHECK(!logging_flash_wants(LOG_LEVEL_INFO, LOG_EVT_TEXT), "INFO is not persisted by default");
    TCHECK(logging_flash_wants(LOG_LEVEL_INFO, LOG_EVT_BOOT) && logging_flash_wants(LOG_LEVEL_INFO, LOG_EVT_WD_BOOT_DIAG),
           "boot and watchdog-diagnosis records are persisted at any level");

    g_mock_time_us = 3 * 1000000LL;
    emit(LOG_LEVEL_INFO, LOG_EVT_BOOT, "boot");                 /* seq 1 -> flash */
    emit(LOG_LEVEL_INFO, LOG_EVT_TEXT, "info only in RAM");     /* seq 2          */
    emit(LOG_LEVEL_WARN, LOG_EVT_TEXT, "warn");                 /* seq 3 -> flash */
    emit(LOG_LEVEL_ERROR, LOG_EVT_FATAL, "error");              /* seq 4 -> flash */
    TCHECK(entry(0, 0).crc == 0xFFFFFFFFu, "nothing on flash before the writer ran (emit never writes)");
    TCHECK(g_mock_part.write_calls == 1, "emit path did not touch the flash (only the header write so far)");

    /* Drain: the writer has not run, the timeout expires. */
    int64_t llT0 = g_mock_time_us;
    TCHECK(!logging_flash_drain(20), "drain times out while records are pending");
    TCHECK(g_mock_time_us - llT0 >= 20000 && g_mock_time_us - llT0 <= 30000, "drain waited about the timeout");
    writer_run();
    TCHECK(logging_flash_drain(20), "drain succeeds once the writer caught up");

    entry_t e0 = entry(0, 0), e1 = entry(0, 1), e2 = entry(0, 2);
    TCHECK(e0.rec.ulSeq == 1 && e1.rec.ulSeq == 3 && e2.rec.ulSeq == 4, "persisted: seq 1, 3, 4 (INFO skipped)");
    TCHECK(e0.rec.ulBootId == 0xA && e0.rec.usEventId == LOG_EVT_BOOT && e0.rec.ucLevel == LOG_LEVEL_INFO &&
           e0.rec.ulUptimeMs == 3000 && e0.rec.ucArgc == 2 && e0.rec.aslArgs[1] == 7 &&
           strcmp(e0.rec.strText, "boot") == 0, "persisted record is complete");
    TCHECK(e1.crc == esp_rom_crc32_le(0, (const uint8_t *)&e1.rec, sizeof e1.rec), "entry carries the CRC32 of the record");
    TCHECK(entry(0, 3).crc == 0xFFFFFFFFu && entry(0, 3).rec.ulSeq == 0xFFFFFFFFu, "area behind the last entry is erased");

    /* Flash level follows the setting; out-of-range is clamped. */
    logging_set_flash_level(LOG_LEVEL_ERROR);
    TCHECK(!logging_flash_wants(LOG_LEVEL_WARN, LOG_EVT_TEXT), "flash level ERROR: WARN no longer persisted");
    logging_set_flash_level(LOG_LEVEL_OFF);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_TEXT) && logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT),
           "flash level OFF: only the boot records");
    logging_set_flash_level((log_level_t)99);
    TCHECK(logging_flash_wants(LOG_LEVEL_TRACE, LOG_EVT_TEXT), "out-of-range flash level is clamped to TRACE");
    logging_set_flash_level(LOG_LEVEL_WARN);

    /* Queue limit: the emit path never blocks, the overflow is counted. */
    uint32_t ulDrop0 = logging_flash_dropped_get();
    for (int i = 0; i < QUEUE_LEN + 3; i++) emit(LOG_LEVEL_WARN, LOG_EVT_TEXT, "burst");
    TCHECK(logging_flash_dropped_get() == ulDrop0 + 3, "3 records beyond the queue length are dropped and counted (%u)",
           (unsigned)(logging_flash_dropped_get() - ulDrop0));
    writer_run();
    TCHECK(logging_flash_drain(0), "dropped records are not waited for");
    TCHECK(entry(0, 3 + QUEUE_LEN - 1).rec.ulSeq != 0xFFFFFFFFu && entry(0, 3 + QUEUE_LEN).rec.ulSeq == 0xFFFFFFFFu,
           "exactly the queued 32 were written");
    log_stats_t st;
    logging_stats_get(&st);
    TCHECK(st.ulNextSeq == 5 + QUEUE_LEN + 3, "the RAM ring kept all of them");
}

/* Second boot: the first boot's records are offered until acknowledged. */
static void suite_previous_boot(void)
{
    uint32_t ulId = 0;
    boot(0xB);
    TCHECK(hdr(1).magic == MAGIC && hdr(1).boot_id == 0xB && hdr(1).generation == 2 && hdr(1).acked == 0xFFFFFFFFu,
           "second boot claims slot 1 with generation 2");
    TCHECK(hdr(0).boot_id == 0xA && hdr(0).generation == 1, "slot 0 (previous boot) untouched");
    TCHECK(logging_previous_boot_available(&ulId) && ulId == 0xA, "previous boot 0xA on offer");

    size_t n = logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024);
    TCHECK(n == 3 + QUEUE_LEN, "all persisted records of the previous boot (%u)", (unsigned)n);
    TCHECK(s_ast[0].ulSeq == 1 && s_ast[1].ulSeq == 3 && s_ast[2].ulSeq == 4 && s_ast[0].ulBootId == 0xA,
           "in write order, with the previous boot id");
    bool bAsc = true;
    for (size_t i = 1; i < n; i++) if (s_ast[i].ulSeq <= s_ast[i - 1].ulSeq) bAsc = false;
    TCHECK(bAsc, "sequence strictly ascending");

    /* Cursor, batch limit and level filter. */
    n = logging_read_previous_boot(3, LOG_LEVEL_OFF, s_ast, 1024);
    TCHECK(n == 1 + QUEUE_LEN && s_ast[0].ulSeq == 4, "cursor 3 -> from seq 4");
    n = logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 2);
    TCHECK(n == 2 && s_ast[1].ulSeq == 3, "batch limit");
    n = logging_read_previous_boot(0, LOG_LEVEL_ERROR, s_ast, 1024);
    TCHECK(n == 1 && s_ast[0].ulSeq == 4, "filter ERROR: one record");
    n = logging_read_previous_boot(0, LOG_LEVEL_WARN, s_ast, 1024);
    TCHECK(n == 2 + QUEUE_LEN && s_ast[0].ulSeq == 3, "filter WARN hides the INFO boot record");
    TCHECK(logging_read_previous_boot(0xFFFFFFF0u, LOG_LEVEL_OFF, s_ast, 1024) == 0, "cursor beyond the end -> 0");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, NULL, 10) == 0 &&
           logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 0) == 0, "NULL buffer / max 0 -> 0");

    /* Paging with the cursor reaches every record. */
    uint32_t ulCursor = 0; unsigned uTotal = 0;
    while ((n = logging_read_previous_boot(ulCursor, LOG_LEVEL_OFF, s_ast, 8)) > 0) {
        ulCursor = s_ast[n - 1].ulSeq;
        uTotal += (unsigned)n;
    }
    TCHECK(uTotal == 3 + QUEUE_LEN, "paged read in batches of 8 delivers all records (%u)", uTotal);

    /* Flash read error: the batch is empty, the offer stays. */
    g_mock_part.fail_read = 1;
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024) == 0, "read error -> no records");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024) == 3 + QUEUE_LEN, "next attempt works again");

    /* Records of this boot go to slot 1 and are not part of the offer. */
    emit(LOG_LEVEL_ERROR, LOG_EVT_FATAL, "boot B error");
    writer_run();
    TCHECK(entry(1, 0).rec.ulBootId == 0xB && entry(1, 0).rec.ulSeq == 1, "own records land in the own slot");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024) == 3 + QUEUE_LEN, "previous-boot view unchanged");

    /* Acknowledge. */
    TCHECK(!logging_ack_previous_boot(0xB), "ack with the wrong boot id refused");
    TCHECK(logging_previous_boot_available(NULL), "offer stays after a refused ack");
    g_mock_part.fail_read = 1;
    TCHECK(!logging_ack_previous_boot(0xA) && logging_previous_boot_available(NULL), "ack: header read error -> refused");
    g_mock_part.fail_write = 1;
    TCHECK(!logging_ack_previous_boot(0xA) && logging_previous_boot_available(NULL), "ack: write error -> refused");
    int iErase0 = g_mock_part.erase_calls;
    TCHECK(logging_ack_previous_boot(0xA), "ack with the offered boot id accepted");
    hdr_t h = hdr(0);
    TCHECK(h.acked == 0 && h.magic == MAGIC && h.boot_id == 0xA && h.generation == 1,
           "ack flag cleared in place, rest of the header intact");
    TCHECK(g_mock_part.erase_calls == iErase0, "ack does not erase");
    TCHECK(entry(0, 0).rec.ulSeq == 1, "records of the acked slot are still on flash");
    TCHECK(!logging_previous_boot_available(&ulId) && ulId == 0, "offer withdrawn");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024) == 0, "nothing to read after the ack");
    TCHECK(!logging_ack_previous_boot(0xA) && !logging_ack_previous_boot(0), "second ack refused");
}

static void suite_slot_choice(void)
{
    uint32_t ulId = 0;

    /* Slot 0 is acked (gen 1), slot 1 pending (gen 2): the acked slot is reused. */
    boot(0xC);
    TCHECK(hdr(0).boot_id == 0xC && hdr(0).generation == 3 && hdr(0).acked == 0xFFFFFFFFu,
           "third boot reuses the acked slot 0, generation 3");
    TCHECK(logging_previous_boot_available(&ulId) && ulId == 0xB, "boot 0xB on offer");
    TCHECK(logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 16) == 1 && strcmp(s_ast[0].strText, "boot B error") == 0,
           "its record is readable");
    TCHECK(logging_ack_previous_boot(0), "ack with id 0 = whatever is offered");
    TCHECK(hdr(1).acked == 0, "slot 1 acked");

    /* Nothing acked on the next two boots: the OLDER generation is overwritten. */
    boot(0xD);
    TCHECK(hdr(1).boot_id == 0xD && hdr(1).generation == 4, "fourth boot: acked slot 1, generation 4");
    TCHECK(logging_previous_boot_available(&ulId) && ulId == 0xC, "boot 0xC on offer");
    boot(0xE);
    TCHECK(hdr(0).boot_id == 0xE && hdr(0).generation == 5, "fifth boot, nothing acked: older slot 0 (gen 3) overwritten");
    TCHECK(hdr(1).boot_id == 0xD, "newer slot kept");
    TCHECK(logging_previous_boot_available(&ulId) && ulId == 0xD, "boot 0xD on offer (0xC was lost unfetched)");

    /* Both acked: older generation again. */
    TCHECK(logging_ack_previous_boot(0xD), "ack 0xD");
    boot(0xF);
    TCHECK(hdr(1).boot_id == 0xF && hdr(1).generation == 6, "acked slot 1 reused, generation 6");
    TCHECK(logging_ack_previous_boot(0xE), "ack 0xE");
    boot(0x10);
    TCHECK(hdr(0).boot_id == 0x10 && hdr(0).generation == 7, "acked slot 0 reused, generation 7");

    /* Same boot id in the other slot (random collision): not offered as "previous". */
    boot(0xF);
    TCHECK(hdr(1).boot_id == 0xF && hdr(1).generation == 8, "older slot 1 overwritten");
    boot(0xF);
    TCHECK(hdr(0).boot_id == 0xF && hdr(0).generation == 9, "next boot with the same id takes slot 0");
    TCHECK(!logging_previous_boot_available(NULL), "other slot carries the own boot id: no offer");

    /* A slot with a damaged header counts as free. */
    memset(g_mock_part.flash + SLOT, 0x00, 4);
    boot(0x20);
    TCHECK(hdr(1).boot_id == 0x20 && hdr(1).generation == 10, "invalid slot 1 is taken first, generation continues");
    TCHECK(logging_previous_boot_available(&ulId) && ulId == 0xF, "valid other slot is offered");
}

static void suite_full_slot_and_damage(void)
{
    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    boot(0x30);
    uint32_t ulDrop0 = logging_flash_dropped_get();
    logging_set_runtime_level(LOG_LEVEL_INFO);

    /* More records than a slot holds, written in queue-sized batches. */
    const unsigned uTotal = (unsigned)ENTRIES_PER_SLOT + 10;
    for (unsigned i = 0; i < uTotal; i++) {
        emit(LOG_LEVEL_WARN, LOG_EVT_TEXT, "fill");
        if ((i % 16) == 15) writer_run();
    }
    writer_run();
    TCHECK(logging_flash_drain(0), "writer consumed everything");
    TCHECK(logging_flash_dropped_get() == ulDrop0 + 10, "records beyond the slot size are dropped and counted (%u)",
           (unsigned)(logging_flash_dropped_get() - ulDrop0));
    TCHECK(hdr(1).magic == 0xFFFFFFFFu, "writer never ran into the neighbouring slot");
    entry_t eLast = entry(0, (unsigned)ENTRIES_PER_SLOT - 1);
    TCHECK(eLast.rec.ulSeq == ENTRIES_PER_SLOT && eLast.crc == esp_rom_crc32_le(0, (const uint8_t *)&eLast.rec, sizeof eLast.rec),
           "last entry of the slot is complete (seq %u)", (unsigned)eLast.rec.ulSeq);

    boot(0x31);
    size_t n = logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024);
    TCHECK(n == ENTRIES_PER_SLOT && s_ast[n - 1].ulSeq == ENTRIES_PER_SLOT, "full slot read back completely (%u records)",
           (unsigned)n);
    uint32_t ulCursor = 0; unsigned uPaged = 0;
    while ((n = logging_read_previous_boot(ulCursor, LOG_LEVEL_OFF, s_ast, 128)) > 0) {
        ulCursor = s_ast[n - 1].ulSeq;
        uPaged += (unsigned)n;
    }
    TCHECK(uPaged == ENTRIES_PER_SLOT, "paged in batches of 128: %u records", uPaged);

    /* Damage in the middle: the scan ends at the first bad CRC. */
    g_mock_part.flash[DATA_OFF + 100 * sizeof(entry_t) + 20] ^= 0x01;
    n = logging_read_previous_boot(0, LOG_LEVEL_OFF, s_ast, 1024);
    TCHECK(n == 100 && s_ast[99].ulSeq == 100, "scan stops at the damaged entry (%u records)", (unsigned)n);

    /* Write error: counted, the tier keeps working. */
    ulDrop0 = logging_flash_dropped_get();
    emit(LOG_LEVEL_ERROR, LOG_EVT_TEXT, "lost");
    emit(LOG_LEVEL_ERROR, LOG_EVT_TEXT, "kept");
    g_mock_part.fail_write = 1;
    writer_run();
    TCHECK(logging_flash_dropped_get() == ulDrop0 + 1, "a failed write is counted as a drop");
    TCHECK(logging_flash_drain(0), "a failed write does not stay pending");
    TCHECK(strcmp(entry(1, 0).rec.strText, "kept") == 0, "the next record is written");
}

static void suite_init_failures(void)
{
    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    g_mock_part.fail_erase = 1;
    boot(0x40);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "erase failure: tier inactive");
    TCHECK(emit(LOG_LEVEL_ERROR, LOG_EVT_FATAL, "still logging"), "RAM logging unaffected");
    TCHECK(logging_flash_drain(10), "inactive tier: drain true");

    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    g_mock_part.fail_write = 1;
    boot(0x41);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "header write failure: tier inactive");

    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    g_mock_rtos.queue_create_fail = 1;
    boot(0x42);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "queue allocation failure: tier inactive");

    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    g_mock_rtos.task_create_fail = 1;
    boot(0x43);
    TCHECK(!logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_BOOT), "task creation failure: tier inactive");
    TCHECK(!logging_previous_boot_available(NULL) || !logging_ack_previous_boot(0), "inactive tier acknowledges nothing");

    /* Header read error at init: the slot counts as invalid and is claimed. */
    mock_part_reset(true, 2 * SLOT, 0x40, "logstore");
    boot(0x44);
    g_mock_part.fail_read = 1;
    boot(0x45);
    TCHECK(hdr(0).boot_id == 0x45, "unreadable slot 0 is treated as free and claimed");
    TCHECK(logging_flash_wants(LOG_LEVEL_ERROR, LOG_EVT_TEXT), "tier active after a transient read error");
}

int main(void)
{
    mock_rtos_reset();
    TCHECK(sizeof(entry_t) == 88, "entry size 88 bytes (%u) — on-flash format", (unsigned)sizeof(entry_t));
    suite_absent();
    suite_first_boot();
    suite_previous_boot();
    suite_slot_choice();
    suite_full_slot_and_damage();
    suite_init_failures();
    TCHECK(g_mock_rtos.critical_depth == 0, "no critical section left open");
    return tcheck_summary("test_logging_flash");
}
