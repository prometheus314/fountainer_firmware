// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test for the CANopen slave core, edge cases
 * (src/components/canopen/src/co_core.c). Complements test_co_core.c, which
 * covers the normal protocol flows; this file exercises protocol errors,
 * limits and timing corners:
 *
 *   SDO     wrong command / toggle, client abort, short frames, timeout,
 *           buffer limits, size mismatch, internal objects
 *   PDO     COB-ID change rules, transmission types, mapping aborts,
 *           n-th SYNC, inhibit time, event timer, RTR, send failures
 *   RPDO    short frame (EMCY 0x8210), synchronous buffering, NMT gating
 *   NMT     addressing, stopped state, reset comm / reset node, boot-up retry
 *   time    32-bit millisecond wrap for heartbeat, SDO timeout, master presence
 */
#include <string.h>

#include "co_core.h"
#include "tcheck.h"

/* ---- fake CAN driver -------------------------------------------------------- */
#define CAP_MAX 128
static co_frame_t s_cap[CAP_MAX];
static int  s_ncap;
static int  s_send_fail;                 /* > 0: that many sends fail */

static bool fake_send(void *arg, const co_frame_t *f)
{
    (void)arg;
    if (s_send_fail > 0) { s_send_fail--; return false; }
    if (s_ncap < CAP_MAX) s_cap[s_ncap++] = *f;
    return true;
}
static void cap_reset(void) { s_ncap = 0; }
static const co_frame_t *last(void) { return s_ncap ? &s_cap[s_ncap - 1] : NULL; }
static int count_id(uint16_t id)
{
    int n = 0;
    for (int i = 0; i < s_ncap; i++) if (s_cap[i].id == id) n++;
    return n;
}

/* ---- fake application object dictionary -------------------------------------- */
static uint8_t  s_u8   = 0x11;           /* 0x2000 rw                           */
static uint16_t s_u16  = 0x2233;         /* 0x2001 rw                           */
static uint32_t s_u32  = 0x44556677;     /* 0x2002 ro                           */
static uint8_t  s_big[CO_SDO_BUF_SIZE + 8];   /* 0x2010 rw, any length          */
static size_t   s_big_len;
static int      s_big_writes;
static uint8_t  s_cmd;                   /* 0x2020 rw u8 (RPDO target)          */
static uint16_t s_setpoint;              /* 0x2021 rw u16 (RPDO target)         */
static int      s_writes;                /* successful application writes       */
static size_t   s_last_write_len;
static bool     s_read_fail;             /* 0x2000 read fails                   */

static uint32_t fake_od_read(void *arg, uint16_t index, uint8_t sub, uint8_t *buf, size_t cap, size_t *len)
{
    (void)arg;
    if (sub != 0) return CO_ABORT_NO_SUBINDEX;
    switch (index) {
    case 0x2000: if (s_read_fail) return CO_ABORT_HW;
                 buf[0] = s_u8; *len = 1; return 0;
    case 0x2001: co_put_u16(buf, s_u16); *len = 2; return 0;
    case 0x2002: co_put_u32(buf, s_u32); *len = 4; return 0;
    case 0x2010: if (cap < s_big_len) return CO_ABORT_OUT_OF_MEMORY;
                 memcpy(buf, s_big, s_big_len); *len = s_big_len; return 0;
    case 0x2020: buf[0] = s_cmd; *len = 1; return 0;
    case 0x2021: co_put_u16(buf, s_setpoint); *len = 2; return 0;
    default: return CO_ABORT_NO_OBJECT;
    }
}
static uint32_t fake_od_write(void *arg, uint16_t index, uint8_t sub, const uint8_t *buf, size_t len)
{
    (void)arg;
    if (sub != 0) return CO_ABORT_NO_SUBINDEX;
    s_last_write_len = len;
    switch (index) {
    case 0x2000: if (len != 1) return CO_ABORT_TYPE_MISMATCH; s_u8 = buf[0]; s_writes++; return 0;
    case 0x2001: if (len != 2) return CO_ABORT_TYPE_MISMATCH; s_u16 = co_get_u16(buf); s_writes++; return 0;
    case 0x2002: return CO_ABORT_READ_ONLY;
    case 0x2010: if (len > sizeof s_big) return CO_ABORT_TYPE_TOO_HIGH;
                 memcpy(s_big, buf, len); s_big_len = len; s_big_writes++; s_writes++; return 0;
    case 0x2020: if (len != 1) return CO_ABORT_TYPE_MISMATCH;
                 if (buf[0] > 5) return CO_ABORT_VALUE_HIGH;
                 s_cmd = buf[0]; s_writes++; return 0;
    case 0x2021: if (len != 2) return CO_ABORT_TYPE_MISMATCH; s_setpoint = co_get_u16(buf); s_writes++; return 0;
    default: return CO_ABORT_NO_OBJECT;
    }
}

static int s_resets, s_node_resets;
static void fake_reset(void *arg, bool bNode) { (void)arg; s_resets++; if (bNode) s_node_resets++; }
static int s_nmt_changes;
static co_nmt_state_t s_nmt_old, s_nmt_new;
static void fake_nmt_changed(void *arg, co_nmt_state_t o, co_nmt_state_t n)
{
    (void)arg; s_nmt_changes++; s_nmt_old = o; s_nmt_new = n;
}

#define NODE_ID 5
#define SDO_RX  (0x600 + NODE_ID)
#define SDO_TX  (0x580 + NODE_ID)
#define HB      (0x700 + NODE_ID)
#define EMCY    (0x080 + NODE_ID)
#define TPDO1   (0x180 + NODE_ID)
#define RPDO1   (0x200 + NODE_ID)

static co_node_t s_node;
static uint32_t  s_now;
static const char *s_dev_name = "Fountainer";

static void node_setup_at(uint32_t now, uint16_t hb_ms, uint8_t node_id)
{
    co_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.node_id = node_id; cfg.heartbeat_ms = hb_ms;
    cfg.device_type = 0x000F0191u; cfg.vendor_id = 1; cfg.product_code = 2; cfg.revision = 3; cfg.serial = 4;
    cfg.device_name = s_dev_name; cfg.hw_version = "1.1.0"; cfg.sw_version = "4.44.0";
    cfg.send = fake_send; cfg.od_read = fake_od_read; cfg.od_write = fake_od_write;
    cfg.on_reset = fake_reset; cfg.on_nmt_changed = fake_nmt_changed;
    s_now = now; s_send_fail = 0; s_read_fail = false;
    co_init(&s_node, &cfg, s_now);
    co_tick(&s_node, s_now);             /* boot-up out */
    cap_reset();
}
static void node_setup(uint16_t hb_ms) { node_setup_at(1000, hb_ms, NODE_ID); }

static void tick(uint32_t dt) { s_now += dt; co_tick(&s_node, s_now); }
static void rxf(uint16_t id, const uint8_t *d, uint8_t dlc, bool rtr)
{
    co_frame_t f; memset(&f, 0, sizeof f);
    f.id = id; f.dlc = dlc; f.rtr = rtr;
    if (d && dlc) memcpy(f.data, d, dlc);
    co_rx(&s_node, &f, s_now);
}
static void rx(uint16_t id, const uint8_t *d, uint8_t dlc) { rxf(id, d, dlc, false); }
static void rx8(uint16_t id, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4, uint8_t b5,
                uint8_t b6, uint8_t b7)
{
    uint8_t d[8] = { b0, b1, b2, b3, b4, b5, b6, b7 };
    rx(id, d, 8);
}
static void nmt_to(uint8_t cmd, uint8_t target) { uint8_t d[2] = { cmd, target }; rx(0x000, d, 2); }
static void nmt(uint8_t cmd) { nmt_to(cmd, NODE_ID); }
static void sync(void) { rx(0x080, NULL, 0); }

/* ---- SDO client helpers ------------------------------------------------------ */
static void sdo_up(uint16_t idx, uint8_t sub) { rx8(SDO_RX, 0x40, (uint8_t)idx, (uint8_t)(idx >> 8), sub, 0, 0, 0, 0); }
static void sdo_up_seg(uint8_t toggle) { rx8(SDO_RX, (uint8_t)(0x60 | (toggle << 4)), 0, 0, 0, 0, 0, 0, 0); }
/* Expedited download of `len` (1..4) bytes of v. */
static void sdo_dn(uint16_t idx, uint8_t sub, uint32_t v, uint8_t len)
{
    rx8(SDO_RX, (uint8_t)(0x23 | ((4 - len) << 2)), (uint8_t)idx, (uint8_t)(idx >> 8), sub,
        (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24));
}
static void sdo_dn_seg_init(uint16_t idx, uint8_t sub, uint32_t size, bool bSized)
{
    rx8(SDO_RX, bSized ? 0x21 : 0x20, (uint8_t)idx, (uint8_t)(idx >> 8), sub,
        (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)(size >> 16), (uint8_t)(size >> 24));
}
static void sdo_dn_seg(uint8_t toggle, const uint8_t *p, uint8_t n, bool bLast)
{
    uint8_t d[8] = { 0 };
    d[0] = (uint8_t)((toggle << 4) | ((7 - n) << 1) | (bLast ? 1 : 0));
    memcpy(&d[1], p, n);
    rx(SDO_RX, d, 8);
}
/* Last frame is an SDO abort with this code for this object? */
static bool is_abort(uint16_t idx, uint8_t sub, uint32_t code)
{
    const co_frame_t *f = last();
    return f && f->id == SDO_TX && f->dlc == 8 && f->data[0] == 0x80 && co_get_u16(&f->data[1]) == idx &&
           f->data[3] == sub && co_get_u32(&f->data[4]) == code;
}
static bool is_dn_ok(uint16_t idx, uint8_t sub)
{
    const co_frame_t *f = last();
    return f && f->id == SDO_TX && f->data[0] == 0x60 && co_get_u16(&f->data[1]) == idx && f->data[3] == sub;
}
/* Expedited upload: value of the last reply, or 0xDEADBEEF if it is not one. */
static uint32_t up_value(void)
{
    const co_frame_t *f = last();
    if (!f || f->id != SDO_TX || (f->data[0] & 0xE3) != 0x43) return 0xDEADBEEFu;
    uint32_t v = 0;
    memcpy(&v, &f->data[4], 4u - ((f->data[0] >> 2) & 3u));
    return v;
}
static uint32_t abort_code(void)
{
    const co_frame_t *f = last();
    return (f && f->id == SDO_TX && f->data[0] == 0x80) ? co_get_u32(&f->data[4]) : 0;
}

/* ---- suites ---------------------------------------------------------------- */

static void suite_sdo_protocol_errors(void)
{
    node_setup(0);

    /* Segment requests without a transfer. */
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "upload segment without a transfer -> abort 0x05040001");
    uint8_t aucSeg[7] = { 1, 2, 3, 4, 5, 6, 7 };
    sdo_dn_seg(0, aucSeg, 7, true);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "download segment without a transfer -> abort 0x05040001");
    TCHECK(s_node.stats.sdo_aborts == 2 && s_node.stats.sdo_requests == 2, "requests and aborts counted");

    /* Block transfer and reserved command specifiers. */
    cap_reset();
    rx8(SDO_RX, 0xA0, 0x10, 0x20, 0, 0, 0, 0, 0);       /* ccs 5: block upload */
    TCHECK(is_abort(0x2010, 0, CO_ABORT_CMD), "block upload rejected, index echoed");
    rx8(SDO_RX, 0xC0, 0x10, 0x20, 0, 0, 0, 0, 0);       /* ccs 6: block download */
    TCHECK(is_abort(0x2010, 0, CO_ABORT_CMD), "block download rejected");
    rx8(SDO_RX, 0xE0, 0x00, 0x20, 7, 0, 0, 0, 0);       /* ccs 7: reserved */
    TCHECK(is_abort(0x2000, 7, CO_ABORT_CMD), "reserved command rejected, sub-index echoed");

    /* Frames that are not SDO requests at all. */
    cap_reset();
    uint32_t ulReq = s_node.stats.sdo_requests;
    uint8_t aucShort[4] = { 0x40, 0x00, 0x20, 0x00 };
    rx(SDO_RX, aucShort, 4);
    rxf(SDO_RX, NULL, 8, true);
    TCHECK(s_ncap == 0 && s_node.stats.sdo_requests == ulReq, "short and remote frames on the SDO id are ignored");
    rx8(0x600 + NODE_ID + 1, 0x40, 0x00, 0x20, 0, 0, 0, 0, 0);
    TCHECK(s_ncap == 0, "SDO request for another node is ignored");

    /* Toggle error during a segmented upload ends the transfer. */
    memset(s_big, 0xA5, sizeof s_big); s_big_len = 20;
    sdo_up(0x2010, 0);
    TCHECK(last() && last()->data[0] == 0x41 && co_get_u32(&last()->data[4]) == 20, "segmented upload initiated (20 bytes)");
    sdo_up_seg(1);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TOGGLE), "first segment with toggle 1 -> abort 0x05030000");
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "transfer is gone after the abort");

    /* Repeating the same toggle later in the transfer. */
    sdo_up(0x2010, 0);
    sdo_up_seg(0);
    TCHECK(last()->data[0] == 0x00, "segment 1 (toggle 0, 7 bytes, more to come)");
    sdo_up_seg(0);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TOGGLE), "repeated toggle 0 -> abort");

    /* Toggle error during a segmented download: nothing written. */
    int iW = s_big_writes;
    sdo_dn_seg_init(0x2010, 0, 10, true);
    TCHECK(is_dn_ok(0x2010, 0), "segmented download initiated");
    sdo_dn_seg(1, aucSeg, 7, false);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TOGGLE), "download segment with toggle 1 -> abort");
    TCHECK(s_big_writes == iW, "aborted download wrote nothing");

    /* Client abort cancels silently. */
    cap_reset();
    sdo_up(0x2010, 0);
    cap_reset();
    rx8(SDO_RX, 0x80, 0x10, 0x20, 0, 0, 0, 0x04, 0x05);
    TCHECK(s_ncap == 0, "client abort is not answered");
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "transfer cancelled by the client abort");

    /* A new initiate replaces a transfer in flight. */
    sdo_up(0x2010, 0);
    sdo_up(0x2001, 0);
    TCHECK(up_value() == 0x2233, "new upload initiate during a transfer is served");
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "the replaced transfer is gone");
}

static void suite_sdo_timeout(void)
{
    node_setup(0);
    s_big_len = 30;
    sdo_up(0x2010, 0);
    cap_reset();
    tick(CO_SDO_TIMEOUT_MS);
    TCHECK(s_ncap == 0, "no abort at exactly the timeout");
    tick(1);
    TCHECK(s_ncap == 1 && is_abort(0x2010, 0, CO_ABORT_TIMEOUT), "stalled transfer aborted with 0x05040000");
    tick(2000);
    TCHECK(s_ncap == 1, "timeout abort sent once");
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "transfer dropped after the timeout");

    /* Segment activity restarts the timeout. */
    sdo_up(0x2010, 0);
    tick(900);
    sdo_up_seg(0);
    cap_reset();
    tick(900);
    TCHECK(s_ncap == 0, "timeout counts from the last segment");
    sdo_up_seg(1);
    TCHECK(last() && last()->id == SDO_TX && (last()->data[0] & 0x10), "transfer continues with toggle 1");
    tick(1001);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TIMEOUT), "and times out when it stalls again");

    /* Download in flight times out as well; the partial data is not written. */
    int iW = s_big_writes;
    uint8_t aucSeg[7] = { 9, 9, 9, 9, 9, 9, 9 };
    sdo_dn_seg_init(0x2010, 0, 14, true);
    sdo_dn_seg(0, aucSeg, 7, false);
    tick(1001);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TIMEOUT) && s_big_writes == iW, "stalled download aborted, nothing written");

    /* An idle node never sends timeouts. */
    cap_reset();
    tick(5000);
    TCHECK(s_ncap == 0, "no abort without a transfer");
}

static void suite_sdo_limits(void)
{
    node_setup(0);
    uint8_t aucData[CO_SDO_BUF_SIZE + 16];
    for (size_t i = 0; i < sizeof aucData; i++) aucData[i] = (uint8_t)(i + 1);

    /* Declared size above the buffer. */
    sdo_dn_seg_init(0x2010, 0, CO_SDO_BUF_SIZE + 1, true);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_OUT_OF_MEMORY), "download of 129 bytes refused at the initiate");

    /* Exactly the buffer size goes through. */
    int iW = s_big_writes;
    sdo_dn_seg_init(0x2010, 0, CO_SDO_BUF_SIZE, true);
    TCHECK(is_dn_ok(0x2010, 0), "download of 128 bytes accepted");
    size_t pos = 0; uint8_t t = 0; bool bAck = true;
    while (pos < CO_SDO_BUF_SIZE) {
        uint8_t n = (uint8_t)((CO_SDO_BUF_SIZE - pos) > 7 ? 7 : (CO_SDO_BUF_SIZE - pos));
        bool bLast = (pos + n == CO_SDO_BUF_SIZE);
        sdo_dn_seg(t, &aucData[pos], n, bLast);
        if (!last() || last()->data[0] != (uint8_t)(0x20 | (t << 4))) bAck = false;
        pos += n; t ^= 1;
    }
    TCHECK(bAck, "every segment acknowledged with the matching toggle");
    TCHECK(s_big_writes == iW + 1 && s_big_len == CO_SDO_BUF_SIZE && memcmp(s_big, aucData, CO_SDO_BUF_SIZE) == 0,
           "128 bytes delivered to the application in one write");

    /* ...and can be read back segmented. */
    sdo_up(0x2010, 0);
    TCHECK(last()->data[0] == 0x41 && co_get_u32(&last()->data[4]) == CO_SDO_BUF_SIZE, "upload of 128 bytes initiated");
    uint8_t aucBack[CO_SDO_BUF_SIZE + 8]; pos = 0; t = 0; bool bEnd = false;
    for (int i = 0; i < 40 && !bEnd; i++) {
        sdo_up_seg(t);
        const co_frame_t *f = last();
        if ((f->data[0] & 0xE0) != 0x00 || ((f->data[0] >> 4) & 1) != t) break;
        size_t n = 7u - ((f->data[0] >> 1) & 7u);
        memcpy(&aucBack[pos], &f->data[1], n);
        pos += n; t ^= 1; bEnd = (f->data[0] & 1) != 0;
    }
    TCHECK(bEnd && pos == CO_SDO_BUF_SIZE && memcmp(aucBack, aucData, CO_SDO_BUF_SIZE) == 0, "128 bytes read back intact");

    /* Unknown size that outgrows the buffer: abort at the overflowing segment. */
    iW = s_big_writes;
    sdo_dn_seg_init(0x2010, 0, 0, false);
    pos = 0; t = 0; bool bAborted = false; int iSegs = 0;
    while (!bAborted && iSegs < 40) {
        sdo_dn_seg(t, &aucData[pos], 7, false);
        iSegs++;
        if (abort_code()) bAborted = true;
        pos += 7; t ^= 1;
    }
    TCHECK(bAborted && abort_code() == CO_ABORT_OUT_OF_MEMORY && iSegs == 19,
           "unsized download aborted when segment %d would exceed 128 bytes", iSegs);
    TCHECK(s_big_writes == iW, "nothing written");

    /* Declared size and delivered size differ. */
    sdo_dn_seg_init(0x2010, 0, 10, true);
    sdo_dn_seg(0, aucData, 7, false);
    sdo_dn_seg(1, aucData, 2, true);                    /* 9 instead of 10 */
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TYPE_MISMATCH) && s_big_writes == iW, "short delivery -> abort 0x06070010, no write");
    sdo_dn_seg_init(0x2010, 0, 5, true);
    sdo_dn_seg(0, aucData, 7, true);                    /* 7 instead of 5 */
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TYPE_MISMATCH) && s_big_writes == iW, "long delivery -> abort, no write");

    /* The application's verdict on a segmented write is passed on. */
    sdo_dn_seg_init(0x2002, 0, 8, true);
    sdo_dn_seg(0, aucData, 7, false);
    sdo_dn_seg(1, aucData, 1, true);
    TCHECK(is_abort(0x2002, 0, CO_ABORT_READ_ONLY), "segmented write to a read-only object -> abort 0x06010002");
    sdo_up_seg(0);
    TCHECK(is_abort(0, 0, CO_ABORT_CMD), "server idle afterwards");

    /* Expedited sizes 1..4 reach the application with their length. */
    sdo_dn(0x2000, 0, 0x7F, 1);
    TCHECK(is_dn_ok(0x2000, 0) && s_u8 == 0x7F && s_last_write_len == 1, "expedited 1 byte");
    sdo_dn(0x2001, 0, 0xBEEF, 2);
    TCHECK(is_dn_ok(0x2001, 0) && s_u16 == 0xBEEF && s_last_write_len == 2, "expedited 2 bytes");
    sdo_dn(0x2010, 0, 0x030201, 3);
    TCHECK(is_dn_ok(0x2010, 0) && s_big_len == 3 && s_big[2] == 3, "expedited 3 bytes");
    sdo_dn(0x2001, 0, 0x01, 1);
    TCHECK(is_abort(0x2001, 0, CO_ABORT_TYPE_MISMATCH) && s_u16 == 0xBEEF, "1 byte into a 2-byte object -> abort, value kept");
    sdo_dn(0x2000, 1, 0, 1);
    TCHECK(is_abort(0x2000, 1, CO_ABORT_NO_SUBINDEX), "unknown sub-index -> abort 0x06090011");
    sdo_dn(0x2FFF, 0, 0, 1);
    TCHECK(is_abort(0x2FFF, 0, CO_ABORT_NO_OBJECT), "unknown object -> abort 0x06020000");
    sdo_dn(0x2020, 0, 9, 1);
    TCHECK(is_abort(0x2020, 0, CO_ABORT_VALUE_HIGH), "application range abort passed on");

    /* Upload of an empty object uses the segmented form with size 0. */
    s_big_len = 0;
    sdo_up(0x2010, 0);
    TCHECK(last()->data[0] == 0x41 && co_get_u32(&last()->data[4]) == 0, "empty object: segmented initiate, size 0");
    sdo_up_seg(0);
    TCHECK(last()->data[0] == 0x0F, "single empty last segment (n = 0, c = 1)");
}

static void suite_internal_objects(void)
{
    s_dev_name = "A device name that is longer than the 31 characters kept";
    node_setup(250);
    s_dev_name = "Fountainer";

    /* Long identity string is capped, not overrun. */
    sdo_up(0x1008, 0);
    TCHECK(last()->data[0] == 0x41 && co_get_u32(&last()->data[4]) == CO_STR_MAX - 1, "device name capped at 31 chars");
    rx8(SDO_RX, 0x80, 0x08, 0x10, 0, 0, 0, 0, 0);       /* drop the transfer */

    /* Identity and SDO parameter records. */
    sdo_up(0x1018, 0); TCHECK(up_value() == 4, "0x1018 sub 0 = 4");
    sdo_up(0x1018, 4); TCHECK(up_value() == 4, "0x1018 sub 4 = serial");
    sdo_up(0x1018, 5); TCHECK(is_abort(0x1018, 5, CO_ABORT_NO_SUBINDEX), "0x1018 sub 5 does not exist");
    sdo_up(0x1200, 1); TCHECK(up_value() == SDO_RX, "0x1200 sub 1 = client->server COB-ID");
    sdo_up(0x1200, 2); TCHECK(up_value() == SDO_TX, "0x1200 sub 2 = server->client COB-ID");
    sdo_up(0x1200, 3); TCHECK(is_abort(0x1200, 3, CO_ABORT_NO_SUBINDEX), "0x1200 sub 3 does not exist");
    sdo_up(0x1014, 0); TCHECK(up_value() == EMCY, "0x1014 = EMCY COB-ID");
    sdo_up(0x1005, 0); TCHECK(up_value() == 0x80, "0x1005 = SYNC COB-ID");
    sdo_up(0x1000, 1); TCHECK(is_abort(0x1000, 1, CO_ABORT_NO_SUBINDEX), "0x1000 has no sub-index 1");
    sdo_up(0x1FFF, 0); TCHECK(is_abort(0x1FFF, 0, CO_ABORT_NO_OBJECT), "unknown profile object -> no object");
    sdo_up(0x1402, 0); TCHECK(is_abort(0x1402, 0, CO_ABORT_NO_OBJECT), "RPDO 3 does not exist");
    sdo_up(0x1804, 0); TCHECK(is_abort(0x1804, 0, CO_ABORT_NO_OBJECT), "TPDO 5 does not exist");

    /* Read-only profile objects. */
    static const uint16_t ausRo[] = { 0x1000, 0x1001, 0x1005, 0x1008, 0x1009, 0x100A, 0x1014, 0x1018, 0x1200 };
    bool bRo = true;
    for (size_t i = 0; i < sizeof ausRo / sizeof ausRo[0]; i++) {
        sdo_dn(ausRo[i], 0, 1, 4);
        if (!is_abort(ausRo[i], 0, CO_ABORT_READ_ONLY)) bRo = false;
    }
    TCHECK(bRo, "identity / error register / COB-ID objects are read-only");

    /* Heartbeat time 0x1017. */
    sdo_up(0x1017, 0); TCHECK(up_value() == 250, "0x1017 reads the configured time");
    sdo_dn(0x1017, 0, 100, 1);
    TCHECK(is_abort(0x1017, 0, CO_ABORT_TYPE_MISMATCH), "0x1017 with 1 byte -> type mismatch");
    sdo_dn(0x1017, 1, 100, 2);
    TCHECK(is_abort(0x1017, 1, CO_ABORT_NO_SUBINDEX), "0x1017 sub 1 does not exist");
    sdo_dn(0x1017, 0, 100, 2);
    TCHECK(is_dn_ok(0x1017, 0), "0x1017 written");
    cap_reset();
    tick(99);
    TCHECK(count_id(HB) == 0, "new heartbeat interval starts at the write");
    tick(1);
    TCHECK(count_id(HB) == 1 && last()->data[0] == CO_NMT_PREOPERATIONAL, "heartbeat after 100 ms");
    sdo_dn(0x1017, 0, 0, 2);
    cap_reset();
    tick(5000);
    TCHECK(count_id(HB) == 0, "heartbeat time 0 switches the producer off");
    co_heartbeat_set(&s_node, 50);
    tick(50);
    TCHECK(count_id(HB) == 1, "co_heartbeat_set restarts the producer");

    /* TPDO communication record. */
    sdo_up(0x1800, 0); TCHECK(up_value() == 5, "0x1800 sub 0 = 5");
    sdo_up(0x1800, 1); TCHECK(up_value() == (0x80000000u | TPDO1), "TPDO1 default: disabled, 0x180 + node id");
    sdo_up(0x1803, 1); TCHECK(up_value() == (0x80000000u | (0x480 + NODE_ID)), "TPDO4 default COB-ID");
    sdo_up(0x1401, 1); TCHECK(up_value() == (0x80000000u | (0x300 + NODE_ID)), "RPDO2 default COB-ID");
    sdo_up(0x1800, 2); TCHECK(up_value() == 255, "default transmission type 255");
    sdo_up(0x1800, 4); TCHECK(up_value() == 0, "compatibility entry reads 0");
    sdo_up(0x1800, 6); TCHECK(is_abort(0x1800, 6, CO_ABORT_NO_SUBINDEX), "0x1800 sub 6 does not exist");
    sdo_dn(0x1800, 0, 5, 1); TCHECK(is_abort(0x1800, 0, CO_ABORT_READ_ONLY), "0x1800 sub 0 read-only");
    sdo_dn(0x1800, 4, 0, 1); TCHECK(is_abort(0x1800, 4, CO_ABORT_READ_ONLY), "0x1800 sub 4 read-only");
    sdo_dn(0x1800, 3, 5, 1); TCHECK(is_abort(0x1800, 3, CO_ABORT_TYPE_MISMATCH), "inhibit time needs 2 bytes");
    sdo_dn(0x1800, 5, 5, 4); TCHECK(is_abort(0x1800, 5, CO_ABORT_TYPE_MISMATCH), "event timer needs 2 bytes");
    sdo_dn(0x1800, 3, 1234, 2); sdo_up(0x1800, 3); TCHECK(up_value() == 1234, "inhibit time round trip (0.1 ms units)");
    sdo_dn(0x1800, 5, 777, 2);  sdo_up(0x1800, 5); TCHECK(up_value() == 777, "event timer round trip");
    sdo_dn(0x1400, 0, 2, 1);    TCHECK(is_abort(0x1400, 0, CO_ABORT_READ_ONLY), "0x1400 sub 0 read-only");
    sdo_up(0x1400, 3);          TCHECK(is_abort(0x1400, 3, CO_ABORT_NO_SUBINDEX), "0x1400 sub 3 does not exist");
}

static void suite_pdo_parameters(void)
{
    node_setup(0);
    const uint32_t aulMap[1] = { 0x20000008u };
    TCHECK(co_tpdo_configure(&s_node, 0, 0, 255, 0, 0, aulMap, 1), "TPDO1 configured (0x2000, 8 bit)");
    TCHECK(!co_tpdo_configure(&s_node, CO_TPDO_COUNT, 0, 255, 0, 0, aulMap, 1), "TPDO index 4 refused");
    TCHECK(!co_tpdo_configure(&s_node, 0, 0, 255, 0, 0, aulMap, CO_PDO_MAP_MAX + 1), "9 mapping entries refused");
    TCHECK(!co_rpdo_configure(&s_node, CO_RPDO_COUNT, 0, 255, aulMap, 1), "RPDO index 2 refused");
    const uint32_t aulBad[1] = { 0x20010008u };          /* u16 object mapped as 8 bit */
    TCHECK(!co_tpdo_configure(&s_node, 1, 0, 255, 0, 0, aulBad, 1), "mapping with the wrong bit length refused");
    sdo_up(0x1801, 1);
    TCHECK(up_value() & 0x80000000u, "a refused configuration leaves the PDO disabled");

    /* COB-ID rules (0x1800 sub 1). */
    sdo_up(0x1800, 1); TCHECK(up_value() == TPDO1, "TPDO1 valid with the default COB-ID");
    sdo_dn(0x1800, 1, 0x1F0, 4);
    TCHECK(is_abort(0x1800, 1, CO_ABORT_PARAM_INCOMPAT), "changing the id of a valid PDO -> abort 0x06040043");
    sdo_dn(0x1800, 1, TPDO1, 4);
    TCHECK(is_dn_ok(0x1800, 1), "rewriting the same id is fine");
    sdo_dn(0x1800, 1, 0x80000000u | TPDO1, 4);
    TCHECK(is_dn_ok(0x1800, 1), "disable (bit 31)");
    sdo_dn(0x1800, 1, 0x800001F0u, 4);
    TCHECK(is_dn_ok(0x1800, 1), "id changed while disabled");
    sdo_dn(0x1800, 1, 0x80000000u, 4);
    TCHECK(is_abort(0x1800, 1, CO_ABORT_VALUE_RANGE), "id 0 refused");
    sdo_dn(0x1800, 1, 0x1F0, 2);
    TCHECK(is_abort(0x1800, 1, CO_ABORT_TYPE_MISMATCH), "COB-ID needs 4 bytes");
    sdo_dn(0x1800, 1, 0x1F0, 4);
    TCHECK(is_dn_ok(0x1800, 1), "enabled with the new id");
    sdo_up(0x1800, 1); TCHECK(up_value() == 0x1F0, "new COB-ID reads back");
    nmt(0x01);
    cap_reset();
    tick(1);
    TCHECK(count_id(0x1F0) == 1 && count_id(TPDO1) == 0, "TPDO is sent on the new id");

    /* Transmission types. */
    sdo_dn(0x1800, 2, 241, 1); TCHECK(is_abort(0x1800, 2, CO_ABORT_VALUE_RANGE), "TPDO type 241 reserved");
    sdo_dn(0x1800, 2, 251, 1); TCHECK(is_abort(0x1800, 2, CO_ABORT_VALUE_RANGE), "TPDO type 251 reserved");
    sdo_dn(0x1800, 2, 240, 2); TCHECK(is_abort(0x1800, 2, CO_ABORT_TYPE_MISMATCH), "type needs 1 byte");
    sdo_dn(0x1800, 2, 253, 1); TCHECK(is_dn_ok(0x1800, 2), "TPDO type 253 (RTR only) accepted");
    cap_reset();
    s_u8 = 0x42;
    tick(100);
    sync();
    TCHECK(count_id(0x1F0) == 0, "RTR-only TPDO is neither event- nor SYNC-driven");
    rxf(0x1F0, NULL, 0, true);
    TCHECK(count_id(0x1F0) == 1 && last()->dlc == 1 && last()->data[0] == 0x42, "...but answers a remote request");
    sdo_dn(0x1400, 2, 241, 1); TCHECK(is_abort(0x1400, 2, CO_ABORT_VALUE_RANGE), "RPDO type 241 reserved");
    sdo_dn(0x1400, 2, 253, 1); TCHECK(is_abort(0x1400, 2, CO_ABORT_VALUE_RANGE), "RPDO type 253 reserved");
    sdo_dn(0x1400, 2, 254, 1); TCHECK(is_dn_ok(0x1400, 2), "RPDO type 254 accepted");
    sdo_dn(0x1400, 2, 0, 1);   TCHECK(is_dn_ok(0x1400, 2), "RPDO type 0 accepted");

    /* Remote request in PRE-OPERATIONAL is consumed but not answered. */
    nmt(0x80);
    cap_reset();
    rxf(0x1F0, NULL, 0, true);
    TCHECK(s_ncap == 0, "no PDO on RTR outside OPERATIONAL");
    rxf(0x1F1, NULL, 0, true);
    TCHECK(s_ncap == 0, "RTR for an unknown id ignored");
}

static void suite_pdo_mapping(void)
{
    node_setup(0);
    const uint32_t aulMap[1] = { 0x20000008u };
    co_tpdo_configure(&s_node, 0, 0, 255, 0, 0, aulMap, 1);

    /* Entries can only be changed while the count is 0. */
    sdo_dn(0x1A00, 1, 0x20010010u, 4);
    TCHECK(is_abort(0x1A00, 1, CO_ABORT_UNSUPPORTED), "entry write with count != 0 -> abort 0x06010000");
    sdo_dn(0x1A00, 0, 0, 4);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_TYPE_MISMATCH), "count needs 1 byte");
    sdo_dn(0x1A00, 0, 0, 1);
    TCHECK(is_dn_ok(0x1A00, 0), "count set to 0");
    sdo_dn(0x1A00, 1, 0x2001, 2);
    TCHECK(is_abort(0x1A00, 1, CO_ABORT_TYPE_MISMATCH), "entry needs 4 bytes");
    sdo_dn(0x1A00, 9, 0x20010010u, 4);
    TCHECK(is_abort(0x1A00, 9, CO_ABORT_NO_SUBINDEX), "entry 9 does not exist");
    sdo_up(0x1A00, 9);
    TCHECK(is_abort(0x1A00, 9, CO_ABORT_NO_SUBINDEX), "entry 9 cannot be read either");
    sdo_dn(0x1A00, 0, CO_PDO_MAP_MAX + 1, 1);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_VALUE_RANGE), "count 9 -> abort 0x06090030");

    /* Validation happens when the count is committed. */
    sdo_dn(0x1A00, 1, 0x2000000Cu, 4);                   /* 12 bit */
    sdo_dn(0x1A00, 0, 1, 1);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_PDO_MAP), "12-bit entry -> abort 0x06040041");
    sdo_dn(0x1A00, 1, 0x2FFF0008u, 4);
    sdo_dn(0x1A00, 0, 1, 1);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_PDO_MAP), "unknown object -> abort 0x06040041");
    sdo_dn(0x1A00, 1, 0x20010008u, 4);                   /* u16 object as 8 bit */
    sdo_dn(0x1A00, 0, 1, 1);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_PDO_MAP), "bit length != object length -> abort 0x06040041");
    sdo_dn(0x1A00, 1, 0x20020020u, 4);
    sdo_dn(0x1A00, 2, 0x20020020u, 4);
    sdo_dn(0x1A00, 3, 0x20000008u, 4);
    sdo_dn(0x1A00, 0, 3, 1);
    TCHECK(is_abort(0x1A00, 0, CO_ABORT_PDO_LENGTH), "72 bits -> abort 0x06040042");
    sdo_up(0x1A00, 0);
    TCHECK(up_value() == 0, "count stays 0 after refused commits");
    nmt(0x01);
    cap_reset();
    tick(100);
    TCHECK(count_id(TPDO1) == 0, "a PDO without mapping is not transmitted");

    /* 64 bits exactly: two u32. */
    sdo_dn(0x1A00, 0, 2, 1);
    TCHECK(is_dn_ok(0x1A00, 0), "two 32-bit entries accepted (64 bits)");
    cap_reset();
    tick(1);
    TCHECK(count_id(TPDO1) == 1 && last()->dlc == 8 && co_get_u32(&last()->data[0]) == 0x44556677u &&
           co_get_u32(&last()->data[4]) == 0x44556677u, "8-byte PDO packed little-endian");

    /* Mixed sizes are packed in mapping order without padding. */
    sdo_dn(0x1A00, 0, 0, 1);
    sdo_dn(0x1A00, 1, 0x20000008u, 4);
    sdo_dn(0x1A00, 2, 0x20010010u, 4);
    sdo_dn(0x1A00, 3, 0x20020020u, 4);
    sdo_dn(0x1A00, 0, 3, 1);
    s_u8 = 0xAA; s_u16 = 0xBBCC;
    cap_reset();
    tick(1);
    static const uint8_t aucWant[7] = { 0xAA, 0xCC, 0xBB, 0x77, 0x66, 0x55, 0x44 };
    TCHECK(count_id(TPDO1) == 1 && last()->dlc == 7 && memcmp(last()->data, aucWant, 7) == 0, "u8 + u16 + u32 packed");

    /* An object that fails to read later suppresses the PDO instead of sending garbage. */
    s_read_fail = true;
    s_u16 = 0x0001;
    cap_reset();
    tick(10);
    TCHECK(count_id(TPDO1) == 0, "no PDO while a mapped object cannot be read");
    s_read_fail = false;
    tick(10);
    TCHECK(count_id(TPDO1) == 1, "PDO resumes with the pending change");

    /* RPDO mapping: application objects only. */
    sdo_dn(0x1600, 1, 0x10170010u, 4);
    sdo_dn(0x1600, 0, 1, 1);
    TCHECK(is_abort(0x1600, 0, CO_ABORT_PDO_MAP), "profile object cannot be mapped into an RPDO");
    sdo_dn(0x1600, 1, 0x20200008u, 4);
    sdo_dn(0x1600, 2, 0x20210010u, 4);
    sdo_dn(0x1600, 0, 2, 1);
    TCHECK(is_dn_ok(0x1600, 0), "RPDO mapping u8 + u16 accepted");
    sdo_up(0x1600, 2);
    TCHECK(up_value() == 0x20210010u, "mapping entry reads back");
}

static void suite_tpdo_timing(void)
{
    node_setup(0);
    const uint32_t aulMap[1] = { 0x20000008u };

    /* n-th SYNC. */
    co_tpdo_configure(&s_node, 0, 0, 3, 0, 0, aulMap, 1);
    sync();
    TCHECK(s_ncap == 0, "SYNC in PRE-OPERATIONAL sends nothing");
    nmt(0x01);
    cap_reset();
    tick(500);
    TCHECK(s_ncap == 0, "synchronous PDO is not event-driven");
    sync(); sync();
    TCHECK(count_id(TPDO1) == 0, "type 3: nothing on SYNC 1 and 2");
    sync();
    TCHECK(count_id(TPDO1) == 1, "type 3: PDO on the 3rd SYNC");
    sync(); sync(); sync();
    TCHECK(count_id(TPDO1) == 2, "and again 3 SYNCs later");
    rxf(0x080, NULL, 0, true);
    rxf(0x080, NULL, 0, true);
    rxf(0x080, NULL, 0, true);
    TCHECK(count_id(TPDO1) == 2, "remote frames on the SYNC id do not count");

    /* Type 1: every SYNC, also unchanged. Type 0: only when the data changed. */
    co_tpdo_configure(&s_node, 0, 0, 1, 0, 0, aulMap, 1);
    cap_reset();
    sync(); sync(); sync();
    TCHECK(count_id(TPDO1) == 3, "type 1: every SYNC");
    co_tpdo_configure(&s_node, 0, 0, 0, 0, 0, aulMap, 1);
    cap_reset();
    sync();
    TCHECK(count_id(TPDO1) == 1, "type 0: first SYNC sends the initial value");
    sync(); sync();
    TCHECK(count_id(TPDO1) == 1, "type 0: unchanged data is not repeated");
    s_u8++;
    TCHECK(count_id(TPDO1) == 1, "type 0: a change waits for the SYNC");
    sync();
    TCHECK(count_id(TPDO1) == 2 && last()->data[0] == s_u8, "type 0: change sent with the next SYNC");

    /* Event-driven with inhibit time 100 ms. */
    co_tpdo_configure(&s_node, 0, 0, 255, 100, 0, aulMap, 1);
    cap_reset();
    tick(1);
    TCHECK(count_id(TPDO1) == 1, "first transmission is not inhibited");
    s_u8++;
    tick(50);
    TCHECK(count_id(TPDO1) == 1, "change inside the inhibit time is held back");
    s_u8++;
    tick(49);
    TCHECK(count_id(TPDO1) == 1, "still held at 99 ms");
    tick(1);
    TCHECK(count_id(TPDO1) == 2 && last()->data[0] == s_u8, "sent at 100 ms with the latest value");
    tick(500);
    TCHECK(count_id(TPDO1) == 2, "no event timer: unchanged data is not repeated");
    co_tpdo_request(&s_node, 0);
    tick(1);
    TCHECK(count_id(TPDO1) == 3, "co_tpdo_request forces a transmission");
    co_tpdo_request(&s_node, CO_TPDO_COUNT);             /* out of range: ignored */

    /* Inhibit time in 0.1-ms units via SDO is rounded up to whole ms. */
    sdo_dn(0x1800, 3, 25, 2);                            /* 2.5 ms -> 3 ms */
    s_u8++;
    tick(100);
    int n0 = count_id(TPDO1);
    s_u8++;
    tick(2);
    TCHECK(count_id(TPDO1) == n0, "2.5-ms inhibit: held at 2 ms");
    tick(1);
    TCHECK(count_id(TPDO1) == n0 + 1, "2.5-ms inhibit: sent at 3 ms");

    /* Event timer: cyclic transmission of unchanged data. */
    co_tpdo_configure(&s_node, 0, 0, 254, 0, 200, aulMap, 1);
    cap_reset();
    tick(1);
    TCHECK(count_id(TPDO1) == 1, "event timer: initial transmission");
    tick(199);
    TCHECK(count_id(TPDO1) == 1, "event timer: nothing at 199 ms");
    tick(1);
    TCHECK(count_id(TPDO1) == 2, "event timer: repeat at 200 ms");
    s_u8++;
    tick(10);
    TCHECK(count_id(TPDO1) == 3, "a change is sent at once and restarts the timer");
    tick(199);
    TCHECK(count_id(TPDO1) == 3, "timer restarted by the change");
    tick(1);
    TCHECK(count_id(TPDO1) == 4, "repeat 200 ms after the change");

    /* A failed send is not remembered as "sent": retried on the next tick. */
    s_u8++;
    s_send_fail = 1;
    uint32_t ulFail = s_node.stats.tx_failed, ulPdo = s_node.stats.pdo_tx;
    tick(1);
    TCHECK(count_id(TPDO1) == 4 && s_node.stats.tx_failed == ulFail + 1 && s_node.stats.pdo_tx == ulPdo,
           "send failure counted, PDO not counted as sent");
    tick(1);
    TCHECK(count_id(TPDO1) == 5 && last()->data[0] == s_u8, "retried on the next tick");

    /* Leaving OPERATIONAL stops PDOs; re-entering sends the current state. */
    nmt(0x80);
    s_u8++;
    cap_reset();
    tick(1000);
    TCHECK(count_id(TPDO1) == 0, "no PDO in PRE-OPERATIONAL");
    nmt(0x01);
    tick(1);
    TCHECK(count_id(TPDO1) == 1, "state sent after the start command");
}

static void suite_rpdo(void)
{
    node_setup(0);
    const uint32_t aulMap[2] = { 0x20200008u, 0x20210010u };       /* cmd u8 + setpoint u16 = 3 bytes */
    TCHECK(co_rpdo_configure(&s_node, 0, 0, 255, aulMap, 2), "RPDO1 configured (event-driven)");
    s_cmd = 0; s_setpoint = 0;
    uint8_t aucOk[3] = { 2, 0x34, 0x12 };

    /* Not OPERATIONAL: consumed, not applied. */
    rx(RPDO1, aucOk, 3);
    TCHECK(s_cmd == 0 && s_node.stats.pdo_rx == 0 && s_ncap == 0, "RPDO ignored in PRE-OPERATIONAL");

    nmt(0x01);
    rx(RPDO1, aucOk, 3);
    TCHECK(s_cmd == 2 && s_setpoint == 0x1234 && s_node.stats.pdo_rx == 1, "RPDO applied in OPERATIONAL");

    /* Too short for the mapping: nothing applied, EMCY 0x8210. */
    cap_reset();
    uint8_t aucShort[2] = { 4, 0x99 };
    rx(RPDO1, aucShort, 2);
    TCHECK(s_cmd == 2 && s_setpoint == 0x1234 && s_node.stats.pdo_rx == 1, "short RPDO applies nothing (not even the first object)");
    TCHECK(s_ncap == 1 && last()->id == EMCY && last()->dlc == 8 && co_get_u16(&last()->data[0]) == 0x8210,
           "EMCY 0x8210 (PDO not processed due to length error)");
    TCHECK((last()->data[2] & CO_ERR_GENERIC) && (s_node.error_register & CO_ERR_GENERIC), "generic error bit set in 0x1001");
    rx(RPDO1, NULL, 0);
    TCHECK(count_id(EMCY) == 2 && s_node.stats.pdo_rx == 1, "empty RPDO: EMCY again");

    /* Longer than the mapping is fine (extra bytes ignored). */
    uint8_t aucLong[8] = { 3, 0x78, 0x56, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE };
    rx(RPDO1, aucLong, 8);
    TCHECK(s_cmd == 3 && s_setpoint == 0x5678 && s_node.stats.pdo_rx == 2, "over-long RPDO applied");

    /* The application refuses one object: the others are still written. */
    uint8_t aucRange[3] = { 9, 0x01, 0x00 };
    rx(RPDO1, aucRange, 3);
    TCHECK(s_cmd == 3 && s_setpoint == 0x0001, "refused object skipped, following object applied");

    /* Frames on other ids are not RPDOs. */
    int iW = s_writes;
    rx(RPDO1 + 1, aucOk, 3);
    rx(0x300 + NODE_ID, aucOk, 3);                       /* RPDO2 is disabled */
    TCHECK(s_writes == iW, "other COB-IDs and the disabled RPDO2 are ignored");

    /* Synchronous RPDO: buffered until SYNC, newest frame wins. */
    co_rpdo_configure(&s_node, 0, 0, 1, aulMap, 2);
    uint8_t aucA[3] = { 1, 0x11, 0x11 }, aucB[3] = { 4, 0x22, 0x22 };
    uint32_t ulRx = s_node.stats.pdo_rx;
    rx(RPDO1, aucA, 3);
    TCHECK(s_cmd == 3, "synchronous RPDO is not applied on reception");
    rx(RPDO1, aucB, 3);
    sync();
    TCHECK(s_cmd == 4 && s_setpoint == 0x2222 && s_node.stats.pdo_rx == ulRx + 1, "applied at SYNC, newest frame only");
    sync();
    TCHECK(s_node.stats.pdo_rx == ulRx + 1, "applied once");

    /* A buffered frame is dropped when the PDO is reconfigured or the node leaves OPERATIONAL. */
    rx(RPDO1, aucA, 3);
    sdo_dn(0x1400, 2, 1, 1);
    sync();
    TCHECK(s_cmd == 4, "buffered frame dropped by a transmission-type write");
    rx(RPDO1, aucA, 3);
    nmt(0x80);
    sync();
    TCHECK(s_cmd == 4, "buffered frame not applied in PRE-OPERATIONAL");

    /* Disabling via SDO stops reception. */
    nmt(0x01);
    sync();                                               /* flush whatever was buffered */
    sdo_dn(0x1400, 1, 0x80000000u | RPDO1, 4);
    TCHECK(is_dn_ok(0x1400, 1), "RPDO1 disabled via SDO");
    iW = s_writes;
    rx(RPDO1, aucB, 3);
    sync();
    TCHECK(s_writes == iW, "disabled RPDO is not received");
}

static void suite_nmt(void)
{
    node_setup(100);
    s_nmt_changes = 0;

    /* Addressing. */
    nmt_to(0x01, NODE_ID + 1);
    TCHECK(co_nmt_state(&s_node) == CO_NMT_PREOPERATIONAL && !s_node.master_seen, "command for another node ignored");
    uint8_t ucOne = 0x01;
    rx(0x000, &ucOne, 1);
    TCHECK(co_nmt_state(&s_node) == CO_NMT_PREOPERATIONAL, "1-byte NMT frame ignored");
    nmt_to(0x55, NODE_ID);
    TCHECK(co_nmt_state(&s_node) == CO_NMT_PREOPERATIONAL && s_nmt_changes == 0, "unknown command ignored");
    nmt_to(0x01, 0);
    TCHECK(co_nmt_state(&s_node) == CO_NMT_OPERATIONAL, "broadcast start");
    TCHECK(s_nmt_changes == 1 && s_nmt_old == CO_NMT_PREOPERATIONAL && s_nmt_new == CO_NMT_OPERATIONAL,
           "state-change callback with old and new state");
    nmt(0x01);
    TCHECK(s_nmt_changes == 1, "no callback when the state does not change");

    /* STOPPED: heartbeat only. */
    nmt(0x02);
    TCHECK(co_nmt_state(&s_node) == CO_NMT_STOPPED, "stop");
    cap_reset();
    sdo_up(0x1000, 0);
    TCHECK(s_ncap == 0, "no SDO in STOPPED");
    static const uint8_t aucMfr[5] = { 1, 2, 3, 4, 5 };
    co_emcy(&s_node, 0xFF01, CO_ERR_DEVICE_SPECIFIC, aucMfr);
    TCHECK(s_ncap == 0 && (s_node.error_register & CO_ERR_DEVICE_SPECIFIC), "no EMCY frame in STOPPED, error register still updated");
    tick(100);
    TCHECK(s_ncap == 1 && last()->id == HB && last()->data[0] == CO_NMT_STOPPED, "heartbeat reports STOPPED (4)");
    nmt(0x80);
    sdo_up(0x1001, 0);
    TCHECK(up_value() == CO_ERR_DEVICE_SPECIFIC, "error register readable again in PRE-OPERATIONAL");

    /* A stop drops an SDO transfer in flight. */
    s_big_len = 20;
    sdo_up(0x2010, 0);
    nmt(0x02);
    nmt(0x80);
    cap_reset();
    tick(2000);
    TCHECK(count_id(SDO_TX) == 0, "no timeout abort for a transfer cancelled by NMT stop");

    /* Reset communication: PDO parameters back to defaults, error register kept. */
    const uint32_t aulMap[1] = { 0x20000008u };
    co_tpdo_configure(&s_node, 0, 0, 255, 0, 0, aulMap, 1);
    s_resets = s_node_resets = 0;
    cap_reset();
    nmt(0x82);
    TCHECK(s_resets == 1 && s_node_resets == 0, "reset-comm callback");
    TCHECK(co_nmt_state(&s_node) == CO_NMT_PREOPERATIONAL, "PRE-OPERATIONAL after reset comm");
    TCHECK(s_node.error_register & CO_ERR_DEVICE_SPECIFIC, "error register survives reset comm");
    tick(1);
    TCHECK(s_ncap == 1 && last()->id == HB && last()->dlc == 1 && last()->data[0] == 0x00, "boot-up message after reset comm");
    sdo_up(0x1800, 1);
    TCHECK(up_value() == (0x80000000u | TPDO1), "TPDO1 back to its default (disabled)");
    sdo_up(0x1A00, 0);
    TCHECK(up_value() == 0, "mapping cleared");

    /* Reset node additionally clears the error register. */
    nmt(0x81);
    TCHECK(s_resets == 2 && s_node_resets == 1 && s_node.error_register == 0, "reset node: callback, error register cleared");

    /* Boot-up is retried while the bus does not accept it; heartbeats wait for it. */
    s_send_fail = 3;
    cap_reset();
    uint32_t ulFail = s_node.stats.tx_failed;
    tick(10); tick(10); tick(10);
    TCHECK(s_ncap == 0 && s_node.stats.tx_failed == ulFail + 3, "boot-up attempts fail and are counted");
    tick(10);
    TCHECK(s_ncap == 1 && last()->data[0] == 0x00, "boot-up goes out once the bus is back");
    tick(99);
    TCHECK(s_ncap == 1, "heartbeat interval starts with the boot-up");
    tick(1);
    TCHECK(s_ncap == 2 && last()->data[0] == CO_NMT_PREOPERATIONAL, "first heartbeat one interval after boot-up");

    /* EMCY error reset clears only the given bits. */
    co_emcy(&s_node, 0x1000, CO_ERR_GENERIC, NULL);
    co_emcy(&s_node, 0xFF01, CO_ERR_DEVICE_SPECIFIC, aucMfr);
    co_emcy(&s_node, 0x0000, CO_ERR_DEVICE_SPECIFIC, NULL);
    TCHECK(s_node.error_register == CO_ERR_GENERIC, "error reset clears only its own bit");
    TCHECK(last()->id == EMCY && co_get_u16(&last()->data[0]) == 0 && last()->data[2] == CO_ERR_GENERIC,
           "error-reset EMCY carries the remaining error register");

    /* Invalid node ids fall back to 127. */
    node_setup_at(1000, 0, 0);
    TCHECK(s_node.cfg.node_id == 127, "node id 0 -> 127");
    node_setup_at(1000, 0, 200);
    TCHECK(s_node.cfg.node_id == 127, "node id 200 -> 127");
    cap_reset();
    rx8(0x600 + 127, 0x40, 0x00, 0x10, 0, 0, 0, 0, 0);
    TCHECK(last() && last()->id == 0x580 + 127, "node answers on the fallback id");
}

/* All timers use unsigned differences; the millisecond counter wraps after 49.7 days. */
static void suite_time_wrap(void)
{
    node_setup_at(0xFFFFFF00u, 100, NODE_ID);            /* 256 ms before the wrap */
    const uint32_t aulMap[1] = { 0x20000008u };
    co_tpdo_configure(&s_node, 0, 0, 254, 0, 100, aulMap, 1);
    nmt(0x01);
    cap_reset();

    /* 600 ms in 10-ms steps across the wrap: 6 heartbeats, 6 or 7 timer PDOs, evenly spaced. */
    for (int i = 0; i < 60; i++) tick(10);
    TCHECK(s_now < 1000, "time wrapped (now %u)", (unsigned)s_now);
    TCHECK(count_id(HB) == 6, "heartbeat keeps its 100-ms rhythm across the wrap (%d in 600 ms)", count_id(HB));
    TCHECK(count_id(TPDO1) == 6 || count_id(TPDO1) == 7, "event-timer PDO keeps its rhythm across the wrap (%d)",
           count_id(TPDO1));

    /* SDO timeout across the wrap. */
    node_setup_at(0xFFFFFE00u, 0, NODE_ID);
    s_big_len = 20;
    sdo_up(0x2010, 0);
    cap_reset();
    tick(600);                                           /* now 0x00000058 */
    TCHECK(s_ncap == 0, "no premature SDO timeout at the wrap");
    tick(400);
    TCHECK(s_ncap == 0, "still inside the timeout at 1000 ms");
    tick(1);
    TCHECK(is_abort(0x2010, 0, CO_ABORT_TIMEOUT), "SDO timeout 1001 ms after the request, across the wrap");

    /* Master presence across the wrap. */
    node_setup_at(0xFFFFFFF0u, 0, NODE_ID);
    TCHECK(!co_master_active(&s_node, s_now, 5000), "no master seen yet");
    sync();
    TCHECK(co_master_active(&s_node, s_now, 5000), "SYNC marks the master present");
    TCHECK(co_master_active(&s_node, s_now + 0x20, 5000), "still present just after the wrap");
    TCHECK(co_master_active(&s_node, s_now + 5000, 5000), "present at exactly the timeout");
    TCHECK(!co_master_active(&s_node, s_now + 5001, 5000), "lost after the timeout");

    /* Inhibit time across the wrap. */
    node_setup_at(0xFFFFFFF0u, 0, NODE_ID);
    co_tpdo_configure(&s_node, 0, 0, 255, 100, 0, aulMap, 1);
    nmt(0x01);
    cap_reset();
    tick(1);
    s_u8++;
    tick(60);                                            /* wrapped, 60 ms since the last PDO */
    TCHECK(count_id(TPDO1) == 1, "inhibit holds across the wrap");
    tick(40);
    TCHECK(count_id(TPDO1) == 2, "and releases 100 ms after the last PDO");
}

int main(void)
{
    suite_sdo_protocol_errors();
    suite_sdo_timeout();
    suite_sdo_limits();
    suite_internal_objects();
    suite_pdo_parameters();
    suite_pdo_mapping();
    suite_tpdo_timing();
    suite_rpdo();
    suite_nmt();
    suite_time_wrap();
    return tcheck_summary("test_co_core_edges");
}
