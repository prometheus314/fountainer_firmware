// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_store — persistent home of the ONE user script (docs/Scripting.md §1).
 *
 * Tier 2 (partition "script", subtype 0x41, 64 kB behind `factory`): two
 * 32-kB slots, each `part_hdr_t` + body. A save erases the OTHER slot,
 * writes the body, verifies it by read-back CRC and only then writes the
 * header with a higher generation number — a power loss leaves the old slot
 * valid. The partition table change is USB-only, so the firmware falls back
 * to tier 1 when the partition is absent and migrates a tier-1 script into
 * the partition on the first boot that finds one.
 *
 * Tier 1 (fallback): two NVS blobs in namespace "scr" — "body" (the script
 * text, no NUL, <= SCRIPT_NVS_MAX_BYTES) and "meta" (script_meta_t incl.
 * CRC-32 + active flag). Body first, meta last, so a torn write leaves a
 * meta whose CRC does not match the body: script_store_read() reports that
 * as "no script" instead of handing a torn body to the engine.
 *
 * script_store_max_bytes() tells the callers the limit of the active tier.
 * All functions are called with the scripting mutex held (scripting.c) or
 * from single-threaded test code; the module itself keeps no lock.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SCRIPT_MAX_BYTES
#define SCRIPT_MAX_BYTES      16384u  /* absolute cap (partition tier): bounded by RAM —
                                       * transfer/stage buffers and the compile peak in the
                                       * 32-kB arena (≈ 3.5 kB + 4.5 x source), not by flash */
#endif
#define SCRIPT_NVS_MAX_BYTES  4096u   /* tier 1: NVS blob (24 KB partition shared with config) */

#define SCRIPT_STORE_NAMESPACE "scr"
#define SCRIPT_PART_LABEL      "script"
#define SCRIPT_PART_SUBTYPE    0x41    /* partitions.csv: script, data, 0x41, 0xf50000, 0x10000 */
#define SCRIPT_PART_HDR_AREA   32u     /* header bytes reserved at each slot start */

typedef struct {
    uint16_t size;      /* body length in bytes; 0 = nothing stored */
    uint32_t crc;       /* CRC-32 (IEEE 802.3, reflected) of the body */
    bool     active;    /* marked for execution by the engine */
} script_meta_t;

/* CRC-32 as used on the wire (same polynomial as zlib); pure, table-free. */
uint32_t script_crc32(const void *data, size_t len);

/* Detect the partition, load the newest valid slot (or the NVS meta blob);
 * migrates an NVS script into a freshly found partition. Returns false only
 * when the active tier is unusable (NVS open failure / partition I/O error);
 * an empty store is a normal true. */
bool script_store_init(void);
/* true when the "script" partition is present and used. */
bool script_store_has_partition(void);
/* Body limit of the active tier: slot capacity (<= SCRIPT_MAX_BYTES) or
 * SCRIPT_NVS_MAX_BYTES. */
size_t script_store_max_bytes(void);
/* Copy of the cached meta (size 0 when nothing is stored). */
void script_store_meta_get(script_meta_t *out);
/* Persist a new body (1..script_store_max_bytes()): body first, then meta
 * with active = false. On failure the previous meta/slot stays in effect. */
bool script_store_save(const char *body, size_t len, script_meta_t *out);
/* Flip the active flag of the stored script (requires size > 0). */
bool script_store_set_active(bool active, script_meta_t *out);
/* Erase body + meta; the store is empty afterwards (idempotent). */
bool script_store_erase(script_meta_t *out);
/* Copy the body into dst (NUL-terminated). Returns the body length, or -1
 * when nothing is stored, dst is too small, or the CRC does not match. */
int  script_store_read(char *dst, size_t cap);
/* Copy `len` bytes of the body starting at `off` into dst (no NUL). Returns
 * the byte count, or -1 when nothing is stored, the range is out of bounds
 * or the tier cannot be read. The body was CRC-verified at init/save. */
int  script_store_read_range(char *dst, size_t off, size_t len);
