// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/* ============================================================================
 * co_core.c — CANopen slave core (CiA 301 subset). PURE C, see co_core.h.
 *
 * Structure:
 *   1. frame helpers / statistics
 *   2. communication-profile object dictionary (0x1000..0x1FFF) served here
 *   3. OD dispatch (internal vs. application callbacks)
 *   4. PDO engine (mapping validation, TPDO build/send, RPDO apply)
 *   5. SDO server (expedited + segmented, aborts, timeout)
 *   6. NMT / SYNC / heartbeat / EMCY
 *   7. public API (co_init, co_rx, co_tick, ...)
 * ========================================================================== */
#include "co_core.h"
#include <string.h>

/* CANopen function codes (11-bit COB-ID = function code << 7 | node id) */
#define COB_NMT          0x000u
#define COB_SYNC         0x080u
#define COB_EMCY_BASE    0x080u
#define COB_TPDO1_BASE   0x180u
#define COB_RPDO1_BASE   0x200u
#define COB_SDO_TX_BASE  0x580u   /* server -> client                     */
#define COB_SDO_RX_BASE  0x600u   /* client -> server                     */
#define COB_HB_BASE      0x700u

#define COB_ID_INVALID   0x80000000u

#define NMT_CMD_START        0x01u
#define NMT_CMD_STOP         0x02u
#define NMT_CMD_PREOP        0x80u
#define NMT_CMD_RESET_NODE   0x81u
#define NMT_CMD_RESET_COMM   0x82u

#define SDO_IDLE          0u
#define SDO_UPLOAD_SEG    1u
#define SDO_DOWNLOAD_SEG  2u

/* ---------------------------------------------------------------------------
 * 1. Frame helpers
 * ------------------------------------------------------------------------- */
/* tx — build a classic CAN data frame and hand it to the owner's send callback.
 *
 * Masks the id to 11 bits, clamps dlc to 8, counts tx_frames/tx_failed.
 * Returns false if no send callback is configured or the driver refused.
 * Called by: tpdo_send, sdo_reply, heartbeat_tick, co_emcy
 * Calls: cfg.send (canopen_task.c cb_send -> twai_transmit)
 * Related: co_stats_t
 */
static bool tx(co_node_t *node, uint16_t id, const uint8_t *data, uint8_t dlc)
{
    co_frame_t f;
    memset(&f, 0, sizeof f);
    f.id  = (uint16_t)(id & 0x7FFu);
    f.dlc = dlc > 8 ? 8 : dlc;
    if (data && f.dlc) memcpy(f.data, data, f.dlc);
    bool ok = node->cfg.send ? node->cfg.send(node->cfg.arg, &f) : false;
    if (ok) node->stats.tx_frames++; else node->stats.tx_failed++;
    return ok;
}

/* nmt_set — change the NMT state and notify the owner (on_nmt_changed) on a real transition.
 *
 * Called by: nmt_rx, node_reset
 * Calls: cfg.on_nmt_changed (canopen_task.c cb_nmt_changed -> LOG_EVT_CAN_NMT, DP Can_Nmt_State)
 */
static void nmt_set(co_node_t *node, co_nmt_state_t eNew)
{
    co_nmt_state_t eOld = node->nmt;
    if (eOld == eNew) return;
    node->nmt = eNew;
    if (node->cfg.on_nmt_changed)
        node->cfg.on_nmt_changed(node->cfg.arg, eOld, eNew);
}

/* str_len_capped — strlen limited to CO_STR_MAX-1 (0 for NULL); length of VISIBLE_STRING objects.
 *
 * Called by: rd_str
 * Related: 0x1008/0x1009/0x100A device name / versions
 */
static size_t str_len_capped(const char *s)
{
    if (!s) return 0;
    size_t n = strlen(s);
    return n > (CO_STR_MAX - 1) ? (CO_STR_MAX - 1) : n;
}

/* ---------------------------------------------------------------------------
 * 2. Communication-profile object dictionary
 * ------------------------------------------------------------------------- */
/* rd_u8 / rd_u16 / rd_u32 / rd_str — OD read helpers: serialise a value little-endian into buf.
 *
 * Return 0 and set *len, or CO_ABORT_OUT_OF_MEMORY when `cap` is too small.
 * Same contract as the application's co_od_read_fn.
 * Called by: od_internal_read
 * Calls: co_put_u16/co_put_u32 (co_core.h), str_len_capped
 */
static uint32_t rd_u8(uint8_t *buf, size_t cap, size_t *len, uint8_t v)
{
    if (cap < 1) return CO_ABORT_OUT_OF_MEMORY;
    buf[0] = v; *len = 1; return 0;
}
static uint32_t rd_u16(uint8_t *buf, size_t cap, size_t *len, uint16_t v)
{
    if (cap < 2) return CO_ABORT_OUT_OF_MEMORY;
    co_put_u16(buf, v); *len = 2; return 0;
}
static uint32_t rd_u32(uint8_t *buf, size_t cap, size_t *len, uint32_t v)
{
    if (cap < 4) return CO_ABORT_OUT_OF_MEMORY;
    co_put_u32(buf, v); *len = 4; return 0;
}
static uint32_t rd_str(uint8_t *buf, size_t cap, size_t *len, const char *s)
{
    size_t n = str_len_capped(s);
    if (cap < n) return CO_ABORT_OUT_OF_MEMORY;
    if (n) memcpy(buf, s, n);
    *len = n; return 0;
}

/* is_internal_index — true for the communication profile area 0x1000..0x1FFF served by this core.
 *
 * Everything else (0x2000+ datapoints, descriptors) goes to the owner's
 * od_read/od_write callbacks.
 * Called by: od_read, od_write
 */
static bool is_internal_index(uint16_t index)
{
    return index >= 0x1000u && index < 0x2000u;
}

/* forward (used by od_internal_read / pdo_map_write before their definition) */
static uint32_t pdo_map_read(const uint32_t *map, uint8_t count, uint8_t sub,
                             uint8_t *buf, size_t cap, size_t *len);
static uint32_t map_validate(co_node_t *node, const uint32_t *map, uint8_t count,
                             bool bForTx);

/* od_internal_read — serve reads of the communication-profile objects (CiA 301 §7.5.2).
 *
 * Fixed objects: 0x1000 device type, 0x1001 error register, 0x1005 SYNC
 * COB-ID, 0x1008/0x1009/0x100A strings, 0x1014 EMCY COB-ID, 0x1017
 * heartbeat time, 0x1018 identity (4 subs), 0x1200 SDO server parameters.
 * Parameter records: 0x1400+n RPDO comm, 0x1600+n RPDO mapping, 0x1800+n
 * TPDO comm (5 subs, sub 4 reserved), 0x1A00+n TPDO mapping. Returns 0 or a
 * CO_ABORT_* code (NO_SUBINDEX / NO_OBJECT / OUT_OF_MEMORY).
 * Called by: od_read
 * Calls: rd_u8/rd_u16/rd_u32/rd_str
 * Related: od_internal_write (writable subset), co_config_t, co_tpdo_t/co_rpdo_t
 */
static uint32_t od_internal_read(co_node_t *node, uint16_t index, uint8_t sub,
                                 uint8_t *buf, size_t cap, size_t *len)
{
    const co_config_t *c = &node->cfg;
    switch (index) {
    case 0x1000: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_u32(buf, cap, len, c->device_type);
    case 0x1001: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_u8(buf, cap, len, node->error_register);
    case 0x1005: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_u32(buf, cap, len, COB_SYNC);
    case 0x1008: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_str(buf, cap, len, c->device_name);
    case 0x1009: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_str(buf, cap, len, c->hw_version);
    case 0x100A: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_str(buf, cap, len, c->sw_version);
    case 0x1014: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_u32(buf, cap, len, (uint32_t)(COB_EMCY_BASE + c->node_id));
    case 0x1017: if (sub) return CO_ABORT_NO_SUBINDEX;
                 return rd_u16(buf, cap, len, c->heartbeat_ms);
    case 0x1018:
        switch (sub) {
        case 0: return rd_u8(buf, cap, len, 4);
        case 1: return rd_u32(buf, cap, len, c->vendor_id);
        case 2: return rd_u32(buf, cap, len, c->product_code);
        case 3: return rd_u32(buf, cap, len, c->revision);
        case 4: return rd_u32(buf, cap, len, c->serial);
        default: return CO_ABORT_NO_SUBINDEX;
        }
    case 0x1200:
        switch (sub) {
        case 0: return rd_u8(buf, cap, len, 2);
        case 1: return rd_u32(buf, cap, len, (uint32_t)(COB_SDO_RX_BASE + c->node_id));
        case 2: return rd_u32(buf, cap, len, (uint32_t)(COB_SDO_TX_BASE + c->node_id));
        default: return CO_ABORT_NO_SUBINDEX;
        }
    default: break;
    }

    if (index >= 0x1400u && index < 0x1400u + CO_RPDO_COUNT) {          /* RPDO comm */
        const co_rpdo_t *p = &node->rpdo[index - 0x1400u];
        switch (sub) {
        case 0: return rd_u8(buf, cap, len, 2);
        case 1: return rd_u32(buf, cap, len, p->cob_id);
        case 2: return rd_u8(buf, cap, len, p->trans_type);
        default: return CO_ABORT_NO_SUBINDEX;
        }
    }
    if (index >= 0x1600u && index < 0x1600u + CO_RPDO_COUNT) {          /* RPDO map */
        const co_rpdo_t *p = &node->rpdo[index - 0x1600u];
        return pdo_map_read(p->map, p->map_count, sub, buf, cap, len);
    }
    if (index >= 0x1800u && index < 0x1800u + CO_TPDO_COUNT) {          /* TPDO comm */
        const co_tpdo_t *p = &node->tpdo[index - 0x1800u];
        switch (sub) {
        case 0: return rd_u8(buf, cap, len, 5);
        case 1: return rd_u32(buf, cap, len, p->cob_id);
        case 2: return rd_u8(buf, cap, len, p->trans_type);
        case 3: return rd_u16(buf, cap, len, p->inhibit_100us);
        case 4: return rd_u8(buf, cap, len, 0);                /* reserved */
        case 5: return rd_u16(buf, cap, len, p->event_ms);
        default: return CO_ABORT_NO_SUBINDEX;
        }
    }
    if (index >= 0x1A00u && index < 0x1A00u + CO_TPDO_COUNT) {          /* TPDO map */
        const co_tpdo_t *p = &node->tpdo[index - 0x1A00u];
        return pdo_map_read(p->map, p->map_count, sub, buf, cap, len);
    }
    return CO_ABORT_NO_OBJECT;
}

/* pdo_cob_id_write — common COB-ID (sub 1) write rule of RPDO/TPDO
 * communication parameters: the 11-bit ID may only change while the PDO is
 * invalid (bit 31), ID 0 is refused. Returns 0 or the SDO abort code; the
 * caller resets its runtime state (pending / have_last) on success.
 * Called by: od_write_std (0x1400.., 0x1800..)
 */
static uint32_t pdo_cob_id_write(uint32_t *pCob, const uint8_t *buf, size_t len)
{
    if (len != 4) return CO_ABORT_TYPE_MISMATCH;
    uint32_t v = co_get_u32(buf);
    bool bOldValid = !(*pCob & COB_ID_INVALID), bNewValid = !(v & COB_ID_INVALID);
    if (bOldValid && bNewValid && ((v ^ *pCob) & 0x7FFu))
        return CO_ABORT_PARAM_INCOMPAT;             /* change ID only while invalid */
    if ((v & 0x7FFu) == 0) return CO_ABORT_VALUE_RANGE;
    *pCob = v & (COB_ID_INVALID | 0x7FFu);
    return 0;
}

/* pdo_map_read — mapping parameter read (0x1600.., 0x1A00..): sub 0 = count,
 * sub 1..CO_PDO_MAP_MAX = entries.
 * Called by: od_read_std
 */
static uint32_t pdo_map_read(const uint32_t *map, uint8_t count, uint8_t sub,
                             uint8_t *buf, size_t cap, size_t *len)
{
    if (sub == 0) return rd_u8(buf, cap, len, count);
    if (sub <= CO_PDO_MAP_MAX) return rd_u32(buf, cap, len, map[sub - 1]);
    return CO_ABORT_NO_SUBINDEX;
}

/* pdo_map_write — mapping parameter write: sub 0 validates the first `count`
 * entries (map_validate, bForTx selects readable vs. writable objects) and
 * activates them; entries may only be written while the mapping is disabled
 * (count 0). Returns 0 or the SDO abort code.
 * Called by: od_write_std (0x1600.., 0x1A00..)
 * Calls: map_validate
 */
static uint32_t pdo_map_write(co_node_t *node, uint32_t *map, uint8_t *pCount, uint8_t sub,
                              const uint8_t *buf, size_t len, bool bForTx)
{
    if (sub == 0) {
        if (len != 1) return CO_ABORT_TYPE_MISMATCH;
        if (buf[0] > CO_PDO_MAP_MAX) return CO_ABORT_VALUE_RANGE;
        uint32_t abort = map_validate(node, map, buf[0], bForTx);
        if (abort) return abort;
        *pCount = buf[0];
        return 0;
    }
    if (sub > CO_PDO_MAP_MAX) return CO_ABORT_NO_SUBINDEX;
    if (len != 4) return CO_ABORT_TYPE_MISMATCH;
    if (*pCount != 0) return CO_ABORT_UNSUPPORTED;   /* disable first (sub0 = 0) */
    map[sub - 1] = co_get_u32(buf);
    return 0;
}

/* forward */
static uint32_t od_read(co_node_t *node, uint16_t index, uint8_t sub,
                        uint8_t *buf, size_t cap, size_t *len);
static uint32_t map_validate(co_node_t *node, const uint32_t *map, uint8_t count,
                             bool bForTx);

/* od_internal_write — serve SDO writes to the writable communication-profile objects.
 *
 * Writable: 0x1017 heartbeat time (restarts the heartbeat timer), PDO comm
 * parameters (COB-ID — the 11-bit id may only change while the PDO is
 * invalid/bit 31 set; transmission type with the CiA range checks; TPDO
 * inhibit/event timer) and PDO mapping (entries only while sub 0 == 0,
 * i.e. "disable, remap, re-enable"; sub 0 validates the whole map via
 * map_validate). Identity and SDO parameters are READ_ONLY. Length is
 * checked strictly against the object size (TYPE_MISMATCH). Returns 0 or
 * a CO_ABORT_* code.
 * Called by: od_write (SDO download, RPDO apply)
 * Calls: map_validate, co_get_u16/co_get_u32
 * Related: od_internal_read, node_reset (defaults restored on reset comm)
 */
static uint32_t od_internal_write(co_node_t *node, uint16_t index, uint8_t sub,
                                  const uint8_t *buf, size_t len)
{
    if (index == 0x1017u) {
        if (sub) return CO_ABORT_NO_SUBINDEX;
        if (len != 2) return CO_ABORT_TYPE_MISMATCH;
        node->cfg.heartbeat_ms = co_get_u16(buf);
        node->hb_last_ms = node->now_ms;
        return 0;
    }
    if (index == 0x1000u || index == 0x1001u || index == 0x1005u ||
        index == 0x1008u || index == 0x1009u || index == 0x100Au ||
        index == 0x1014u || index == 0x1018u || index == 0x1200u)
        return CO_ABORT_READ_ONLY;

    if (index >= 0x1400u && index < 0x1400u + CO_RPDO_COUNT) {
        co_rpdo_t *p = &node->rpdo[index - 0x1400u];
        switch (sub) {
        case 0: return CO_ABORT_READ_ONLY;
        case 1: {
            uint32_t abort = pdo_cob_id_write(&p->cob_id, buf, len);
            if (!abort) p->pending = false;
            return abort;
        }
        case 2: if (len != 1) return CO_ABORT_TYPE_MISMATCH;
                if (buf[0] > 240 && buf[0] < 254) return CO_ABORT_VALUE_RANGE;
                p->trans_type = buf[0]; p->pending = false; return 0;
        default: return CO_ABORT_NO_SUBINDEX;
        }
    }
    if (index >= 0x1600u && index < 0x1600u + CO_RPDO_COUNT) {
        co_rpdo_t *p = &node->rpdo[index - 0x1600u];
        return pdo_map_write(node, p->map, &p->map_count, sub, buf, len, false);
    }
    if (index >= 0x1800u && index < 0x1800u + CO_TPDO_COUNT) {
        co_tpdo_t *p = &node->tpdo[index - 0x1800u];
        switch (sub) {
        case 0: return CO_ABORT_READ_ONLY;
        case 1: {
            uint32_t abort = pdo_cob_id_write(&p->cob_id, buf, len);
            if (!abort) p->have_last = false;
            return abort;
        }
        case 2: if (len != 1) return CO_ABORT_TYPE_MISMATCH;
                if (buf[0] > 240 && buf[0] < 252) return CO_ABORT_VALUE_RANGE;
                p->trans_type = buf[0]; p->sync_count = 0; return 0;
        case 3: if (len != 2) return CO_ABORT_TYPE_MISMATCH;
                p->inhibit_100us = co_get_u16(buf); return 0;
        case 4: return CO_ABORT_READ_ONLY;
        case 5: if (len != 2) return CO_ABORT_TYPE_MISMATCH;
                p->event_ms = co_get_u16(buf); return 0;
        default: return CO_ABORT_NO_SUBINDEX;
        }
    }
    if (index >= 0x1A00u && index < 0x1A00u + CO_TPDO_COUNT) {
        co_tpdo_t *p = &node->tpdo[index - 0x1A00u];
        uint32_t abort = pdo_map_write(node, p->map, &p->map_count, sub, buf, len, true);
        if (!abort && sub == 0) p->have_last = false;
        return abort;
    }
    return CO_ABORT_NO_OBJECT;
}

/* ---------------------------------------------------------------------------
 * 3. OD dispatch
 * ------------------------------------------------------------------------- */
/* od_read — route an object read to the internal OD or the application callback.
 *
 * *len is cleared first. Without an od_read callback every application
 * index aborts with NO_OBJECT. The application callback may take locks
 * (canopen_task.c od_read_cb takes dp_lock) — this runs in the CAN task.
 * Called by: map_validate, tpdo_build, sdo_upload_initiate
 * Calls: od_internal_read, cfg.od_read
 */
static uint32_t od_read(co_node_t *node, uint16_t index, uint8_t sub,
                        uint8_t *buf, size_t cap, size_t *len)
{
    *len = 0;
    if (is_internal_index(index))
        return od_internal_read(node, index, sub, buf, cap, len);
    if (!node->cfg.od_read) return CO_ABORT_NO_OBJECT;
    return node->cfg.od_read(node->cfg.arg, index, sub, buf, cap, len);
}

/* od_write — route an object write to the internal OD or the application callback.
 *
 * Application writes (0x2000+) land in canopen_task.c od_write_cb ->
 * task_com_apply_dp_write (full dp_write validation, NVS persist).
 * Called by: rpdo_apply, sdo_download_initiate (expedited), sdo_download_segment (last)
 * Calls: od_internal_write, cfg.od_write
 */
static uint32_t od_write(co_node_t *node, uint16_t index, uint8_t sub,
                         const uint8_t *buf, size_t len)
{
    if (is_internal_index(index))
        return od_internal_write(node, index, sub, buf, len);
    if (!node->cfg.od_write) return CO_ABORT_NO_OBJECT;
    return node->cfg.od_write(node->cfg.arg, index, sub, buf, len);
}

/* ---------------------------------------------------------------------------
 * 4. PDO engine
 * ------------------------------------------------------------------------- */
/* map_validate — check a PDO mapping list (index<<16 | sub<<8 | bits) before it is enabled.
 *
 * Rules: bit length in {8,16,32,64}, total <= 64 bits (PDO_LENGTH), every
 * object readable (PDO_MAP); for TPDOs the object's byte length must equal
 * bits/8; RPDOs may not target communication objects (< 0x2000). Returns 0
 * or the CO_ABORT_* code for the SDO reply.
 * Called by: od_internal_write (0x1600/0x1A00 sub 0), co_tpdo_configure, co_rpdo_configure
 * Calls: od_read
 */
static uint32_t map_validate(co_node_t *node, const uint32_t *map, uint8_t count,
                             bool bForTx)
{
    unsigned bits_total = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t index = (uint16_t)(map[i] >> 16);
        uint8_t  sub   = (uint8_t)(map[i] >> 8);
        uint8_t  bits  = (uint8_t)map[i];
        if (bits != 8 && bits != 16 && bits != 32 && bits != 64)
            return CO_ABORT_PDO_MAP;
        bits_total += bits;
        if (bits_total > 64) return CO_ABORT_PDO_LENGTH;
        /* The object must exist and (for TPDOs) be readable with exactly
         * the mapped length; RPDO targets are only checked for existence. */
        uint8_t tmp[CO_SDO_BUF_SIZE];
        size_t  len = 0;
        uint32_t abort = od_read(node, index, sub, tmp, sizeof tmp, &len);
        if (abort) return CO_ABORT_PDO_MAP;
        if (bForTx && len != (size_t)bits / 8u) return CO_ABORT_PDO_MAP;
        if (!bForTx && index < 0x2000u) return CO_ABORT_PDO_MAP;   /* no comm objects in RPDOs */
    }
    return 0;
}

/* tpdo_build — concatenate the mapped objects of a TPDO into data[] (max 8 bytes).
 *
 * Build TPDO n into data[]; returns the byte length, or -1 if a mapped
 * object cannot be read (PDO is then not sent).
 * Each mapped object is read through od_read (application callback for
 * datapoints), so this is the per-tick cost of on-change detection.
 * Called by: tpdo_send, tpdo_changed (one pass per tick: the built frame is
 *            handed on to tpdo_send_frame)
 * Calls: od_read
 */
static int tpdo_build(co_node_t *node, const co_tpdo_t *p, uint8_t *data)
{
    unsigned pos = 0;
    for (uint8_t i = 0; i < p->map_count; i++) {
        uint16_t index = (uint16_t)(p->map[i] >> 16);
        uint8_t  sub   = (uint8_t)(p->map[i] >> 8);
        unsigned n     = (uint8_t)p->map[i] / 8u;
        uint8_t  tmp[CO_SDO_BUF_SIZE];
        size_t   len = 0;
        if (od_read(node, index, sub, tmp, sizeof tmp, &len) || len != n || pos + n > 8)
            return -1;
        memcpy(data + pos, tmp, n);
        pos += n;
    }
    return (int)pos;
}

/* tpdo_send_frame — transmit an already built TPDO frame; on success remember
 * data/time for change/inhibit.
 *
 * Resets sync_count (synchronous types) and sets have_last so the next
 * tpdo_changed compares against this frame.
 * Called by: tpdo_send, tpdo_tick, sync_rx (after tpdo_changed built the frame)
 * Calls: tx
 * Related: co_stats_t.pdo_tx -> DP Can_Pdo_Tx_Count
 */
static void tpdo_send_frame(co_node_t *node, co_tpdo_t *p, const uint8_t *data, int n)
{
    if (tx(node, (uint16_t)(p->cob_id & 0x7FFu), data, (uint8_t)n)) {
        node->stats.pdo_tx++;
        p->last_tx_ms = node->now_ms;
        p->have_last  = true;
        p->last_len   = (uint8_t)n;
        memcpy(p->last_data, data, (size_t)n);
        p->sync_count = 0;
    }
}

/* tpdo_send — build and transmit one TPDO. Silently skips when a mapped
 * object is unreadable.
 * Called by: sync_rx (cyclic synchronous types), pdo_rx (RTR)
 * Calls: tpdo_build, tpdo_send_frame
 */
static void tpdo_send(co_node_t *node, co_tpdo_t *p)
{
    uint8_t data[8];
    int n = tpdo_build(node, p, data);
    if (n < 0) return;
    tpdo_send_frame(node, p, data, n);
}

/* tpdo_enabled — a TPDO takes part only with a valid COB-ID (bit 31 clear) and >= 1 mapping.
 *
 * Called by: tpdo_tick, sync_rx, pdo_rx
 */
static bool tpdo_enabled(const co_tpdo_t *p)
{
    return !(p->cob_id & COB_ID_INVALID) && p->map_count > 0;
}

/* tpdo_changed — build the current PDO content into data[] / *pn and report
 * whether it differs from the last transmitted frame (the caller then sends
 * exactly this frame via tpdo_send_frame — one od_read pass per tick).
 *
 * true also when nothing was sent yet (have_last false — e.g. after NMT
 * start or co_tpdo_request). false (and *pn < 0) if the PDO cannot be built.
 * Called by: tpdo_tick (types 254/255), sync_rx (type 0 acyclic)
 * Calls: tpdo_build
 */
static bool tpdo_changed(co_node_t *node, co_tpdo_t *p, uint8_t *data, int *pn)
{
    int n = tpdo_build(node, p, data);
    *pn = n;
    if (n < 0) return false;
    if (!p->have_last || p->last_len != (uint8_t)n) return true;
    return memcmp(p->last_data, data, (size_t)n) != 0;
}

/* tpdo_tick — time-driven TPDO transmission for the event-driven types (254/255).
 *
 * Event-driven TPDOs (254/255): inhibit + on-change + event timer.
 * Only in OPERATIONAL. Per TPDO: respect the inhibit time (0.1-ms units,
 * rounded up to ms) since the last transmission, then send if the event
 * timer expired (event_ms, 0 = off) or the content changed. Synchronous
 * types (0..240) are handled in sync_rx, RTR types (252/253) in pdo_rx.
 * Called by: co_tick (every CAN task cycle, 10 ms)
 * Calls: tpdo_enabled, tpdo_changed, tpdo_send_frame
 */
static void tpdo_tick(co_node_t *node)
{
    if (node->nmt != CO_NMT_OPERATIONAL) return;
    for (uint8_t i = 0; i < CO_TPDO_COUNT; i++) {
        co_tpdo_t *p = &node->tpdo[i];
        if (!tpdo_enabled(p) || p->trans_type < 254) continue;
        uint32_t since = node->now_ms - p->last_tx_ms;
        uint32_t inhibit_ms = ((uint32_t)p->inhibit_100us + 9u) / 10u;
        if (p->have_last && since < inhibit_ms) continue;
        bool bTimer = p->event_ms && (!p->have_last || since >= p->event_ms);
        uint8_t data[8];
        int n;
        bool bChanged = tpdo_changed(node, p, data, &n);   /* builds the frame */
        if (n >= 0 && (bTimer || bChanged))
            tpdo_send_frame(node, p, data, n);
    }
}

/* rpdo_apply — write the bytes of a received RPDO into its mapped objects.
 *
 * A frame shorter than the mapping is rejected as a whole with EMCY
 * 0x8210 (no partial writes). Write errors of individual objects cannot
 * be reported (no SDO context) and are ignored; pdo_rx counts the frame.
 * Called by: pdo_rx (asynchronous types), sync_rx (buffered synchronous RPDOs)
 * Calls: od_write, co_emcy
 * Related: Fon_Pump_Command via RPDO1 (canopen_task.c default mapping)
 */
static void rpdo_apply(co_node_t *node, co_rpdo_t *p, const uint8_t *data, uint8_t len)
{
    /* CiA 301 §7.2.2.1.2: a PDO shorter than its mapping is not processed
     * at all (no partial writes) and reported as EMCY 0x8210. */
    unsigned need = 0;
    for (uint8_t i = 0; i < p->map_count; i++) need += (uint8_t)p->map[i] / 8u;
    if (need > len) {
        static const uint8_t mfr[5] = {0};
        co_emcy(node, 0x8210u, CO_ERR_GENERIC, mfr);
        return;
    }
    unsigned pos = 0;
    for (uint8_t i = 0; i < p->map_count; i++) {
        uint16_t index = (uint16_t)(p->map[i] >> 16);
        uint8_t  sub   = (uint8_t)(p->map[i] >> 8);
        unsigned n     = (uint8_t)p->map[i] / 8u;
        (void)od_write(node, index, sub, data + pos, n);   /* errors: no SDO context to report */
        pos += n;
    }
    node->stats.pdo_rx++;
}

/* sync_rx — SYNC consumer: synchronous TPDOs out, buffered synchronous RPDOs applied.
 *
 * Only in OPERATIONAL. TPDO type 0 = acyclic (send if changed), 1..240 =
 * every n-th SYNC (sync_count). Then every RPDO with a pending frame
 * (held by pdo_rx) is applied.
 * Called by: co_rx on COB-ID 0x080 (data frame)
 * Calls: tpdo_enabled, tpdo_changed, tpdo_send_frame, tpdo_send, rpdo_apply
 */
static void sync_rx(co_node_t *node)
{
    if (node->nmt != CO_NMT_OPERATIONAL) return;
    for (uint8_t i = 0; i < CO_TPDO_COUNT; i++) {
        co_tpdo_t *p = &node->tpdo[i];
        if (!tpdo_enabled(p) || p->trans_type > 240) continue;
        if (p->trans_type == 0) {                     /* acyclic: only if changed */
            uint8_t data[8];
            int n;
            if (tpdo_changed(node, p, data, &n)) tpdo_send_frame(node, p, data, n);
        } else if (++p->sync_count >= p->trans_type) {
            tpdo_send(node, p);                       /* resets sync_count */
        }
    }
    for (uint8_t i = 0; i < CO_RPDO_COUNT; i++) {
        co_rpdo_t *p = &node->rpdo[i];
        if (p->pending) { p->pending = false; rpdo_apply(node, p, p->data, p->len); }
    }
}

/* pdo_rx — match a non-SDO/NMT/SYNC frame against the PDO COB-IDs; true if it was ours.
 *
 * RTR on an enabled TPDO COB-ID -> answer with the current data (only in
 * OPERATIONAL, but the frame still counts as "addressed to us"). A data
 * frame on an enabled RPDO COB-ID is applied immediately (types 254/255)
 * or parked until the next SYNC (types <= 240); ignored outside
 * OPERATIONAL. Returning true lets co_rx note master presence.
 * Called by: co_rx
 * Calls: tpdo_enabled, tpdo_send, rpdo_apply
 */
static bool pdo_rx(co_node_t *node, const co_frame_t *f)
{
    /* RTR on a TPDO COB-ID: answer with the current data (types 252/253
     * and — tolerant — the event-driven ones). */
    if (f->rtr) {
        for (uint8_t i = 0; i < CO_TPDO_COUNT; i++) {
            co_tpdo_t *p = &node->tpdo[i];
            if (tpdo_enabled(p) && (p->cob_id & 0x7FFu) == f->id) {
                if (node->nmt == CO_NMT_OPERATIONAL) tpdo_send(node, p);
                return true;
            }
        }
        return false;
    }
    for (uint8_t i = 0; i < CO_RPDO_COUNT; i++) {
        co_rpdo_t *p = &node->rpdo[i];
        if ((p->cob_id & COB_ID_INVALID) || p->map_count == 0 ||
            (p->cob_id & 0x7FFu) != f->id) continue;
        if (node->nmt != CO_NMT_OPERATIONAL) return true;
        if (p->trans_type <= 240) {                   /* synchronous: hold until SYNC */
            p->pending = true; p->len = f->dlc; memcpy(p->data, f->data, 8);
        } else {
            rpdo_apply(node, p, f->data, f->dlc);
        }
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------------------
 * 5. SDO server
 * ------------------------------------------------------------------------- */
/* sdo_reply — transmit an 8-byte SDO server response on 0x580 + node id.
 *
 * Called by: sdo_abort, sdo_upload_initiate, sdo_upload_segment,
 *            sdo_download_initiate, sdo_download_segment
 * Calls: tx
 */
static void sdo_reply(co_node_t *node, const uint8_t d[8])
{
    tx(node, (uint16_t)(COB_SDO_TX_BASE + node->cfg.node_id), d, 8);
}

/* sdo_abort — send an SDO abort (cs 0x80, index/sub, CO_ABORT_* code) and drop any transfer.
 *
 * Also counts stats.sdo_aborts. Used both for request errors and for the
 * server-side transfer timeout in co_tick.
 * Called by: sdo_upload_initiate/segment, sdo_download_initiate/segment, sdo_rx, co_tick
 * Calls: sdo_reply
 * Related: CO_ABORT_* codes in co_core.h
 */
static void sdo_abort(co_node_t *node, uint16_t index, uint8_t sub, uint32_t code)
{
    uint8_t d[8] = {0x80, 0, 0, 0, 0, 0, 0, 0};
    co_put_u16(&d[1], index); d[3] = sub; co_put_u32(&d[4], code);
    sdo_reply(node, d);
    node->stats.sdo_aborts++;
    node->sdo.state = SDO_IDLE;
}

/* sdo_upload_initiate — answer "initiate upload" (client reads an object).
 *
 * Reads the object into node->sdo.buf (max CO_SDO_BUF_SIZE). 1..4 bytes:
 * expedited reply (scs 2, e=1, s=1, n = 4-len) and done. Longer: reply
 * with the size (0x41 + u32) and enter SDO_UPLOAD_SEG; segments follow via
 * sdo_upload_segment. Any read abort code is forwarded as SDO abort.
 * Called by: sdo_rx (ccs 2)
 * Calls: od_read, sdo_abort, sdo_reply
 */
static void sdo_upload_initiate(co_node_t *node, uint16_t index, uint8_t sub)
{
    size_t len = 0;
    uint32_t abort = od_read(node, index, sub, node->sdo.buf, sizeof node->sdo.buf, &len);
    if (abort) { sdo_abort(node, index, sub, abort); return; }

    uint8_t d[8] = {0};
    co_put_u16(&d[1], index); d[3] = sub;
    /* Expedited transfer carries 1..4 bytes (n = 4-len, n in 0..3). A zero-
     * length object (e.g. empty version string) must go the segmented way
     * (size 0, one empty last segment) — n = 4 is outside CiA 301. */
    if (len >= 1 && len <= 4) {                       /* expedited */
        d[0] = (uint8_t)(0x43u | ((4u - len) << 2));  /* scs=2, e=1, s=1, n */
        memcpy(&d[4], node->sdo.buf, len);
        node->sdo.state = SDO_IDLE;
    } else {                                          /* segmented, size indicated */
        d[0] = 0x41;
        co_put_u32(&d[4], (uint32_t)len);
        node->sdo.state  = SDO_UPLOAD_SEG;
        node->sdo.index  = index; node->sdo.sub = sub;
        node->sdo.len    = len;   node->sdo.pos = 0;
        node->sdo.toggle = 0;
        node->sdo.last_ms = node->now_ms;
    }
    sdo_reply(node, d);
}

/* sdo_upload_segment — serve one 7-byte segment of a running segmented upload.
 *
 * Verifies the toggle bit (abort CO_ABORT_TOGGLE on mismatch, CO_ABORT_CMD
 * when no upload is running), encodes n (unused bytes) and the last-segment
 * flag c, advances pos/toggle and refreshes the timeout stamp. Returns to
 * SDO_IDLE after the last segment.
 * Called by: sdo_rx (ccs 3)
 * Calls: sdo_abort, sdo_reply
 */
static void sdo_upload_segment(co_node_t *node, uint8_t cmd)
{
    if (node->sdo.state != SDO_UPLOAD_SEG) {
        sdo_abort(node, 0, 0, CO_ABORT_CMD); return;
    }
    uint8_t toggle = (cmd >> 4) & 1u;
    if (toggle != node->sdo.toggle) {
        sdo_abort(node, node->sdo.index, node->sdo.sub, CO_ABORT_TOGGLE); return;
    }
    size_t remain = node->sdo.len - node->sdo.pos;
    size_t n = remain > 7 ? 7 : remain;
    bool bLast = (n == remain);
    uint8_t d[8] = {0};
    d[0] = (uint8_t)((toggle << 4) | ((7u - n) << 1) | (bLast ? 1u : 0u));
    memcpy(&d[1], node->sdo.buf + node->sdo.pos, n);
    node->sdo.pos += n;
    node->sdo.toggle ^= 1u;
    node->sdo.last_ms = node->now_ms;
    if (bLast) node->sdo.state = SDO_IDLE;
    sdo_reply(node, d);
}

/* sdo_download_initiate — answer "initiate download" (client writes an object).
 *
 * Expedited (e=1): 1..4 payload bytes (n from the command byte when s=1,
 * else 4) are written immediately via od_write and confirmed with 0x60.
 * Segmented: the announced size (s=1) must fit CO_SDO_BUF_SIZE
 * (OUT_OF_MEMORY otherwise); enters SDO_DOWNLOAD_SEG and confirms, data
 * arrives via sdo_download_segment.
 * Called by: sdo_rx (ccs 1)
 * Calls: od_write, sdo_abort, sdo_reply, co_get_u32
 */
static void sdo_download_initiate(co_node_t *node, uint8_t cmd, uint16_t index,
                                  uint8_t sub, const uint8_t *payload)
{
    bool e = (cmd & 0x02u) != 0, s = (cmd & 0x01u) != 0;
    if (e) {                                          /* expedited: 1..4 bytes */
        size_t len = s ? 4u - ((cmd >> 2) & 3u) : 4u;
        uint32_t abort = od_write(node, index, sub, payload, len);
        if (abort) { sdo_abort(node, index, sub, abort); return; }
        uint8_t d[8] = {0x60, 0, 0, 0, 0, 0, 0, 0};
        co_put_u16(&d[1], index); d[3] = sub;
        node->sdo.state = SDO_IDLE;
        sdo_reply(node, d);
        return;
    }
    size_t expected = s ? co_get_u32(payload) : 0;
    if (expected > sizeof node->sdo.buf) {
        sdo_abort(node, index, sub, CO_ABORT_OUT_OF_MEMORY); return;
    }
    node->sdo.state  = SDO_DOWNLOAD_SEG;
    node->sdo.index  = index; node->sdo.sub = sub;
    node->sdo.len    = expected; node->sdo.pos = 0;
    node->sdo.toggle = 0;
    node->sdo.last_ms = node->now_ms;
    uint8_t d[8] = {0x60, 0, 0, 0, 0, 0, 0, 0};
    co_put_u16(&d[1], index); d[3] = sub;
    sdo_reply(node, d);
}

/* sdo_download_segment — accumulate one segment of a segmented download; write on the last.
 *
 * Toggle/state checks as in the upload path; n = 7 - unused bytes. Buffer
 * overflow aborts with OUT_OF_MEMORY; a final length differing from the
 * announced size aborts with TYPE_MISMATCH. On the last segment the whole
 * buffer is written through od_write (its abort code is forwarded),
 * otherwise a segment ack (0x20 | toggle) is sent.
 * Called by: sdo_rx (ccs 0)
 * Calls: od_write, sdo_abort, sdo_reply
 */
static void sdo_download_segment(co_node_t *node, uint8_t cmd, const uint8_t *payload)
{
    if (node->sdo.state != SDO_DOWNLOAD_SEG) {
        sdo_abort(node, 0, 0, CO_ABORT_CMD); return;
    }
    uint8_t toggle = (cmd >> 4) & 1u;
    if (toggle != node->sdo.toggle) {
        sdo_abort(node, node->sdo.index, node->sdo.sub, CO_ABORT_TOGGLE); return;
    }
    size_t n = 7u - ((cmd >> 1) & 7u);
    bool bLast = (cmd & 1u) != 0;
    if (node->sdo.pos + n > sizeof node->sdo.buf) {
        sdo_abort(node, node->sdo.index, node->sdo.sub, CO_ABORT_OUT_OF_MEMORY); return;
    }
    memcpy(node->sdo.buf + node->sdo.pos, payload, n);
    node->sdo.pos += n;
    node->sdo.last_ms = node->now_ms;
    uint8_t d[8] = {0};
    d[0] = (uint8_t)(0x20u | (toggle << 4));
    node->sdo.toggle ^= 1u;
    if (bLast) {
        if (node->sdo.len && node->sdo.pos != node->sdo.len) {
            sdo_abort(node, node->sdo.index, node->sdo.sub, CO_ABORT_TYPE_MISMATCH); return;
        }
        uint32_t abort = od_write(node, node->sdo.index, node->sdo.sub,
                                  node->sdo.buf, node->sdo.pos);
        node->sdo.state = SDO_IDLE;
        if (abort) { sdo_abort(node, node->sdo.index, node->sdo.sub, abort); return; }
    }
    sdo_reply(node, d);
}

/* sdo_rx — dispatch an SDO request (0x600 + node id) by its client command specifier.
 *
 * Malformed frames (dlc < 8, RTR) are ignored. ccs 0..3 = download
 * segment / download initiate / upload initiate / upload segment, ccs 4 =
 * client abort (transfer dropped silently), everything else (block
 * transfer 5/6) is refused with CO_ABORT_CMD.
 * Called by: co_rx
 * Calls: sdo_download_segment, sdo_download_initiate, sdo_upload_initiate,
 *        sdo_upload_segment, sdo_abort
 * Related: co_stats_t.sdo_requests -> DP Can_Sdo_Count
 */
static void sdo_rx(co_node_t *node, const co_frame_t *f)
{
    if (f->dlc < 8 || f->rtr) return;                 /* malformed: ignore  */
    node->stats.sdo_requests++;
    uint8_t  cmd   = f->data[0];
    uint8_t  ccs   = cmd >> 5;
    uint16_t index = co_get_u16(&f->data[1]);
    uint8_t  sub   = f->data[3];
    switch (ccs) {
    case 0: sdo_download_segment(node, cmd, &f->data[1]); break;
    case 1: sdo_download_initiate(node, cmd, index, sub, &f->data[4]); break;
    case 2: sdo_upload_initiate(node, index, sub); break;
    case 3: sdo_upload_segment(node, cmd); break;
    case 4: node->sdo.state = SDO_IDLE; break;        /* client abort       */
    default: sdo_abort(node, index, sub, CO_ABORT_CMD); break;   /* block transfer etc. */
    }
}

/* ---------------------------------------------------------------------------
 * 6. NMT / heartbeat / EMCY
 * ------------------------------------------------------------------------- */
/* node_reset — NMT "reset node" (bResetNode) / "reset communication" common path.
 *
 * Drops any SDO transfer, restores every TPDO/RPDO to its CiA default
 * (predefined COB-ID, invalid, type 255, no mapping), clears the error
 * register on a node reset, passes through INITIALISING, calls the owner's
 * on_reset (which re-applies the application PDO set via
 * co_tpdo_configure/co_rpdo_configure), queues the boot-up message and
 * enters PRE-OPERATIONAL.
 * Called by: nmt_rx (0x81/0x82), co_init (with on_reset suppressed)
 * Calls: cfg.on_reset, nmt_set
 */
static void node_reset(co_node_t *node, bool bResetNode)
{
    node->sdo.state = SDO_IDLE;
    for (uint8_t i = 0; i < CO_TPDO_COUNT; i++) {
        co_tpdo_t *p = &node->tpdo[i];
        memset(p, 0, sizeof *p);
        p->cob_id = COB_ID_INVALID | (uint32_t)(COB_TPDO1_BASE + 0x100u * i + node->cfg.node_id);
        p->trans_type = 255;
    }
    for (uint8_t i = 0; i < CO_RPDO_COUNT; i++) {
        co_rpdo_t *p = &node->rpdo[i];
        memset(p, 0, sizeof *p);
        p->cob_id = COB_ID_INVALID | (uint32_t)(COB_RPDO1_BASE + 0x100u * i + node->cfg.node_id);
        p->trans_type = 255;
    }
    if (bResetNode) node->error_register = 0;
    node->nmt = CO_NMT_INITIALISING;
    if (node->cfg.on_reset) node->cfg.on_reset(node->cfg.arg, bResetNode);
    node->bootup_pending = true;
    node->hb_last_ms = node->now_ms;
    nmt_set(node, CO_NMT_PREOPERATIONAL);
}

/* nmt_rx — handle an NMT command (COB-ID 0) addressed to this node or broadcast (0).
 *
 * start -> OPERATIONAL (all TPDOs are marked "not sent yet" so they go out
 * at once), stop -> STOPPED (SDO transfer dropped), enter pre-op, reset
 * node / reset communication -> node_reset. Unknown commands are ignored.
 * Called by: co_rx
 * Calls: nmt_set, node_reset
 */
static void nmt_rx(co_node_t *node, const co_frame_t *f)
{
    if (f->dlc < 2) return;
    uint8_t cmd = f->data[0], target = f->data[1];
    if (target != 0 && target != node->cfg.node_id) return;
    switch (cmd) {
    case NMT_CMD_START:      nmt_set(node, CO_NMT_OPERATIONAL);
                             for (uint8_t i = 0; i < CO_TPDO_COUNT; i++) node->tpdo[i].have_last = false;
                             break;
    case NMT_CMD_STOP:       nmt_set(node, CO_NMT_STOPPED); node->sdo.state = SDO_IDLE; break;
    case NMT_CMD_PREOP:      nmt_set(node, CO_NMT_PREOPERATIONAL); break;
    case NMT_CMD_RESET_NODE: node_reset(node, true);  break;
    case NMT_CMD_RESET_COMM: node_reset(node, false); break;
    default: break;
    }
}

/* heartbeat_tick — send the pending boot-up message, then the periodic heartbeat (0x700 + id).
 *
 * The boot-up frame (payload 0x00) is retried every tick until the driver
 * accepts it; no heartbeat is produced before that. Afterwards a heartbeat
 * carrying the NMT state goes out whenever heartbeat_ms (0x1017; 0 = off)
 * elapsed since the last one.
 * Called by: co_tick
 * Calls: tx
 * Related: co_heartbeat_set, od_internal_write 0x1017
 */
static void heartbeat_tick(co_node_t *node)
{
    if (node->bootup_pending) {
        uint8_t d = 0x00;                             /* boot-up            */
        if (tx(node, (uint16_t)(COB_HB_BASE + node->cfg.node_id), &d, 1)) {
            node->bootup_pending = false;
            node->hb_last_ms = node->now_ms;
        }
        return;
    }
    if (node->cfg.heartbeat_ms == 0) return;
    if (node->now_ms - node->hb_last_ms >= node->cfg.heartbeat_ms) {
        uint8_t d = (uint8_t)node->nmt;
        tx(node, (uint16_t)(COB_HB_BASE + node->cfg.node_id), &d, 1);
        node->hb_last_ms = node->now_ms;
    }
}

/* co_emcy — update the error register (0x1001) and transmit an EMCY frame (0x80 + node id).
 *
 * code != 0 sets err_bits, code == 0 ("error reset") clears them. The frame
 * (code, error register, 5 manufacturer bytes) is sent in PRE-OPERATIONAL
 * and OPERATIONAL only; in STOPPED/INITIALISING just the register changes.
 * Called by: canopen_task.c (pump fault -> EMCY, fault cleared -> code 0), rpdo_apply (0x8210)
 * Calls: tx, co_put_u16
 * Related: co_stats_t.emcy_tx -> DP Can_Emcy_Count, LOG_EVT_CAN_EMCY
 */
void co_emcy(co_node_t *node, uint16_t code, uint8_t err_bits, const uint8_t mfr[5])
{
    if (code == CO_EMCY_NO_ERROR) node->error_register &= (uint8_t)~err_bits;
    else                          node->error_register |= err_bits;
    if (node->nmt == CO_NMT_STOPPED || node->nmt == CO_NMT_INITIALISING) return;
    uint8_t d[8] = {0};
    co_put_u16(&d[0], code);
    d[2] = node->error_register;
    if (mfr) memcpy(&d[3], mfr, 5);
    if (tx(node, (uint16_t)(COB_EMCY_BASE + node->cfg.node_id), d, 8))
        node->stats.emcy_tx++;
}

/* ---------------------------------------------------------------------------
 * 7. Public API
 * ------------------------------------------------------------------------- */
/* co_init — zero the node, copy the config (node id clamped to 1..127, else 127) and reset it.
 *
 * Runs the "reset node" path without the on_reset callback (the owner is
 * still inside its own init and configures the PDOs right after this
 * call). on_nmt_changed IS invoked for the INITIALISING -> PRE-OPERATIONAL
 * transition. The config struct is copied, callbacks stay bound.
 * Called by: canopen_init / start_all (src/device/canopen_task.c), host test
 * Calls: node_reset
 * Related: co_tpdo_configure, co_rpdo_configure (application defaults)
 */
void co_init(co_node_t *node, const co_config_t *cfg, uint32_t now_ms)
{
    memset(node, 0, sizeof *node);
    node->cfg = *cfg;
    if (node->cfg.node_id == 0 || node->cfg.node_id > 127) node->cfg.node_id = 127;
    node->now_ms = now_ms;
    /* Same path as an NMT "reset node", but without the owner callback
     * (the owner is in the middle of its own init). */
    co_reset_fn saved = node->cfg.on_reset;
    node->cfg.on_reset = 0;
    node_reset(node, true);
    node->cfg.on_reset = saved;
}

/* co_tpdo_configure — owner-side setup of TPDO n (0..3) with a validated mapping; enables it.
 *
 * cob_id 0 selects the predefined id 0x180/0x280/0x380/0x480 + node id.
 * inhibit_ms is stored in 0.1-ms units (max 6553 ms). Returns false for a
 * bad n/count or a mapping that fails map_validate (then nothing changes).
 * Called by: canopen_task.c start_all / cb_reset (default PDO set), host test
 * Calls: map_validate
 * Related: od_internal_write (the same parameters are writable by the master via SDO)
 */
bool co_tpdo_configure(co_node_t *node, uint8_t n, uint16_t cob_id,
                       uint8_t trans_type, uint16_t inhibit_ms,
                       uint16_t event_ms, const uint32_t *map, uint8_t count)
{
    if (n >= CO_TPDO_COUNT || count > CO_PDO_MAP_MAX) return false;
    if (map_validate(node, map, count, true) != 0) return false;
    co_tpdo_t *p = &node->tpdo[n];
    p->cob_id = cob_id ? (uint32_t)(cob_id & 0x7FFu)
                       : (uint32_t)(COB_TPDO1_BASE + 0x100u * n + node->cfg.node_id);
    p->trans_type    = trans_type;
    p->inhibit_100us = (uint16_t)(inhibit_ms * 10u);
    p->event_ms      = event_ms;
    p->map_count     = count;
    if (count) memcpy(p->map, map, count * sizeof map[0]);
    p->have_last = false; p->sync_count = 0;
    return true;
}

/* co_rpdo_configure — owner-side setup of RPDO n (0..1) with a validated mapping; enables it.
 *
 * cob_id 0 selects 0x200/0x300 + node id. Clears a pending synchronous
 * frame. Returns false for a bad n/count or an invalid mapping.
 * Called by: canopen_task.c start_all / cb_reset, host test
 * Calls: map_validate
 */
bool co_rpdo_configure(co_node_t *node, uint8_t n, uint16_t cob_id,
                       uint8_t trans_type, const uint32_t *map, uint8_t count)
{
    if (n >= CO_RPDO_COUNT || count > CO_PDO_MAP_MAX) return false;
    if (map_validate(node, map, count, false) != 0) return false;
    co_rpdo_t *p = &node->rpdo[n];
    p->cob_id = cob_id ? (uint32_t)(cob_id & 0x7FFu)
                       : (uint32_t)(COB_RPDO1_BASE + 0x100u * n + node->cfg.node_id);
    p->trans_type = trans_type;
    p->map_count  = count;
    if (count) memcpy(p->map, map, count * sizeof map[0]);
    p->pending = false;
    return true;
}

/* master_note — record that a frame addressed to this node just arrived (master presence).
 *
 * Called by: co_rx (NMT to us/broadcast, SYNC, SDO request, matched PDO/RTR)
 * Related: co_master_active, DPs Can_Master_Active / Can_Master_Age_S (canopen_task.c)
 */
static void master_note(co_node_t *node)
{
    node->master_seen    = true;
    node->last_master_ms = node->now_ms;
}

/* co_rx — feed one received CAN frame through the protocol (NMT -> SYNC -> SDO -> PDO).
 *
 * Updates now_ms and rx_frames. NMT is always processed; nothing else in
 * INITIALISING; SYNC also in STOPPED (sync_rx then does nothing); SDO and
 * PDO only outside STOPPED. Frames for other nodes fall through silently.
 * Single-context contract: call from the same task as co_tick.
 * Called by: canopen_task_cycle (src/device/canopen_task.c) per TWAI frame, host test
 * Calls: master_note, nmt_rx, sync_rx, sdo_rx, pdo_rx
 */
void co_rx(co_node_t *node, const co_frame_t *f, uint32_t now_ms)
{
    node->now_ms = now_ms;
    node->stats.rx_frames++;
    if (f->id == COB_NMT) {
        if (f->dlc >= 2 && (f->data[1] == 0 || f->data[1] == node->cfg.node_id)) master_note(node);
        nmt_rx(node, f);
        return;
    }
    if (node->nmt == CO_NMT_INITIALISING) return;
    if (f->id == COB_SYNC && !f->rtr) { master_note(node); sync_rx(node); return; }
    if (node->nmt == CO_NMT_STOPPED) return;          /* only NMT + heartbeat */
    if (f->id == (uint16_t)(COB_SDO_RX_BASE + node->cfg.node_id)) {
        master_note(node); sdo_rx(node, f); return;
    }
    if (pdo_rx(node, f)) master_note(node);
}

/* co_master_active — true while the last master frame is younger than timeout_ms (one seen).
 *
 * Called by: canopen_task_cycle (DP Can_Master_Active, timeout from DP Can_Master_Timeout_Ms,
 *            LOG_EVT_CAN_MASTER edge records)
 * Related: master_note
 */
bool co_master_active(const co_node_t *node, uint32_t now_ms, uint32_t timeout_ms)
{
    return node->master_seen && (now_ms - node->last_master_ms) <= timeout_ms;
}

/* co_tick — time-driven work per cycle: boot-up/heartbeat, SDO transfer timeout, event TPDOs.
 *
 * A segmented SDO transfer idle for more than CO_SDO_TIMEOUT_MS is aborted
 * towards the client (CO_ABORT_TIMEOUT). Call every ~10 ms from the CAN
 * task (co_rx context).
 * Called by: canopen_task_cycle (src/device/canopen_task.c), host test
 * Calls: heartbeat_tick, sdo_abort, tpdo_tick
 */
void co_tick(co_node_t *node, uint32_t now_ms)
{
    node->now_ms = now_ms;
    heartbeat_tick(node);
    if (node->sdo.state != SDO_IDLE &&
        now_ms - node->sdo.last_ms > CO_SDO_TIMEOUT_MS) {
        sdo_abort(node, node->sdo.index, node->sdo.sub, CO_ABORT_TIMEOUT);
    }
    tpdo_tick(node);
}

/* co_tpdo_request — force TPDO n out on the next tpdo_tick (bypasses change detection/inhibit).
 *
 * Implemented by clearing have_last; the inhibit check is skipped for a
 * PDO without a "last" frame. Only effective in OPERATIONAL.
 * Called by: canopen_task.c (after a pump fault/state change, and all TPDOs on master return)
 * Related: tpdo_tick, tpdo_changed
 */
void co_tpdo_request(co_node_t *node, uint8_t n)
{
    if (n < CO_TPDO_COUNT) node->tpdo[n].have_last = false;
}

/* co_nmt_state — current NMT state (heartbeat encoding values).
 *
 * Called by: canopen_task_cycle (DPs Can_State / Can_Nmt_State, TPDO gating)
 */
co_nmt_state_t co_nmt_state(const co_node_t *node) { return node->nmt; }

/* co_heartbeat_set — owner-side change of the heartbeat period (0x1017); restarts the timer.
 *
 * Mirrors what an SDO write to 0x1017 does. 0 disables the heartbeat.
 * Called by: canopen_task.c config re-apply (DP Can_Heartbeat_Ms changed)
 * Related: heartbeat_tick, od_internal_write
 */
void co_heartbeat_set(co_node_t *node, uint16_t ms)
{
    node->cfg.heartbeat_ms = ms;
    node->hb_last_ms = node->now_ms;
}
