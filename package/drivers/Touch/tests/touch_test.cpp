// SPDX-License-Identifier: BSD-2-Clause-Patent
// First host test for package/Touch/Hx83121.c: the Himax HX83121A protocol layer (bus framing,
// chip-ID probe with its safe-mode fallback, and the 68-byte touch event packet) driven over the
// real QcomGeniSpi engine against a register-level model of the QPUV3 serial engine, with an
// HX83121A register-bank model behind it.
//
// Two things are being checked, and they are different:
//   - the SE side: every frame Hx83121.c builds (F2 write phases, F3 read phases, the 4-byte
//     little-endian address latch, the read-control write, the 68-byte event fetch) reaches the
//     engine as one full-duplex transfer of the right length, with the right slave-address phase
//     bytes on the wire;
//   - the chip side: the probe's accept/safe-mode/retry logic and the event packet decode,
//     including every guard (all-zero packet, checksum, release frame, out-of-range coordinate,
//     count nibble wider than the point slots).
//
// Hx83121.c drives the real shared engine directly: its handle is QcomGeniSpi (package/_Qcom/geni),
// the same struct the kernel runtime fills with the mapped SE window. There is no shim left between
// the protocol layer and the engine, so what this suite clocks on the wire is what a boot clocks.
#include "../Hx83121.h"
#include "../DaguTouchBoard.h"
#include "../DaguHidReport.h"
#include "soc/Qcom/geni/QcomGeniSpi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned gChecks;

static void fail(const char *what, int line)
{
    printf("FAIL touch_test.cpp:%d: %s\n", line, what);
    exit(1);
}

#define CHECK(c)                      \
    do {                              \
        ++gChecks;                    \
        if (!(c)) fail(#c, __LINE__); \
    } while (0)

#define FIFO_DEPTH 16u
#define RXQ_WORDS 1024u

/* The HX83121A register-bank behaviour the protocol layer depends on, behind the SE model. */
struct HxChip {
    UINT32 latchedAddr;      // the 4-byte address written to register 0x00
    UINT8 id[4];             // what the chip-ID register answers
    INT32 sleeping;          // a controller still asleep answers zeros until safe mode
    UINT8 safeLow, safeHigh; // the last values written to registers 0x31 / 0x32
    UINT32 safeLowWrites, safeHighWrites;
    UINT8 eventPacket[68];
    UINT8 readCtl;
};

/* The serial engine. One command at a time, FIFO mode, 8-bit words packed four to a word. */
struct Sim {
    UINT32 reg[0x1000 / 4];
    UINT32 wrapVer, hwParam0, fwRev, ifDisable;
    UINT32 txq[FIFO_DEPTH + 8], txn, txWordBytes;
    UINT32 rxq[RXQ_WORDS], rxh, rxt;
    UINT32 curWord, curBytes, lastValid;
    INT32 active, txOps, rxOps;
    UINT32 txLeft, rxLeft, txTotal, rxTotal;
    UINT32 irq;
    INT32 stuck;
    UINT32 writesCancel, writesAbort;
    UINT32 lastCmd0;
    // The frame the engine is clocking: every TX byte in order, plus the read-phase answers.
    UINT8 frame[320];
    UINT32 frameLen;
    UINT32 frameCount, frameApplied;
    UINT32 lastLen;
    HxChip chip;
};

static void hxReset(Sim *m)
{
    memset(m, 0, sizeof *m);
    m->wrapVer = 0x40010000u;
    m->hwParam0 = (32u << 24) | (FIFO_DEPTH << 16);
    m->fwRev = QCOM_GENI_PROTO_SPI << QCOM_GENI_FW_PROTO_SHIFT;
    m->reg[SE_GENI_SER_M_CLK_CFG / 4] = 1u;
    m->chip.id[0] = 0x00u;   // bus marker
    m->chip.id[1] = 0x1au;   // variant
    m->chip.id[2] = 0x12u;   // series
    m->chip.id[3] = 0x83u;   // model | 0x80
}

/* One register byte of the HX83121A, addressed through the 4-byte latch. */
static UINT8 hxRegByte(const Sim *m, UINT32 addr)
{
    if (addr >= 0x900000d0u && addr <= 0x900000d3u) {
        if (m->chip.sleeping) return 0x00u;
        return m->chip.id[addr - 0x900000d0u];
    }
    return 0x00u;
}

/* The byte the controller shifts out at position pos of the current frame. The address phase is
 * {F3|F2, cmd, 0x00}, so the answer starts at byte 3 (Hx83121.h: HX_SPI_PREFIX). */
static UINT8 hxChipByte(Sim *m, UINT32 pos)
{
    if (pos < 3u || m->frame[0] != 0xF3u) return 0x00u;
    switch (m->frame[1]) {
    case 0x08u:                       // register read data, at the latched address
        return hxRegByte(m, m->chip.latchedAddr + (pos - 3u));
    case 0x13u:                       // bus liveness
        return (pos == 3u) ? 0x01u : 0x00u;
    case 0x30u:                       // touch event stack
        return (pos - 3u < sizeof m->chip.eventPacket) ? m->chip.eventPacket[pos - 3u] : 0x00u;
    default:
        return 0x00u;
    }
}

/* A complete frame has been clocked out: apply it to the chip (the write phases are the only ones
 * that change state). */
static void hxChipApply(Sim *m)
{
    const UINT8 *f = m->frame;
    const UINT32 len = m->frameLen;
    if (len < 2u) return;
    if (f[0] != 0xF2u) return;                    // F3 phases only read
    switch (f[1]) {
    case 0x00u:                                   // latch a 4-byte address, little endian
        if (len == 6u)
            m->chip.latchedAddr = (UINT32)f[2] | ((UINT32)f[3] << 8) | ((UINT32)f[4] << 16) |
                                  ((UINT32)f[5] << 24);
        break;
    case 0x0cu:                                   // read control
        if (len == 3u) m->chip.readCtl = f[2];
        break;
    case 0x31u:                                   // safe-mode password, low byte
        if (len == 3u) {
            m->chip.safeLow = f[2];
            m->chip.safeLowWrites++;                                   // still asleep until 0x32
        }
        break;
    case 0x32u:                                   // safe-mode password, high byte
        if (len == 3u) {
            m->chip.safeHigh = f[2];
            m->chip.safeHighWrites++;
            if (m->chip.safeLow == 0x27u && f[2] == 0x95u) m->chip.sleeping = 0;
            if (f[2] == 0x00u) m->chip.safeLow = 0;                   // soft exit
        }
        break;
    default:
        break;
    }
}

static void finishRxWord(Sim *m)
{
    m->rxq[m->rxt++ % RXQ_WORDS] = m->curWord;
    m->curWord = 0;
    m->curBytes = 0;
}

static void tick(Sim *m)
{
    if (!m->active || m->stuck) return;
    for (UINT32 k = 0; k < 8; ++k) {
        UINT32 in = 0;
        if (m->txOps) {
            if (m->txLeft == 0) break;
            if (m->txn == 0) break;                            // underrun
            in = m->txq[0] & 0xffu;
            m->txq[0] >>= 8;
            m->txLeft--;
            if (++m->txWordBytes == 4u || m->txLeft == 0) {
                for (UINT32 i = 1; i < m->txn; ++i) m->txq[i - 1] = m->txq[i];
                m->txn--;
                m->txWordBytes = 0;
            }
        }
        const UINT32 pos = m->frameLen;
        if (m->frameLen < sizeof m->frame) m->frame[m->frameLen++] = (UINT8)in;
        if (!m->rxOps) continue;
        if (m->rxLeft == 0) break;
        const UINT8 out = hxChipByte(m, pos);
        m->curWord |= (UINT32)out << (8 * m->curBytes);
        m->curBytes++;
        m->rxLeft--;
        if (m->curBytes == 4u) finishRxWord(m);
        if (m->rxLeft == 0) {
            m->lastValid = m->curBytes;
            if (m->curBytes) finishRxWord(m);
            m->irq |= QCOM_GENI_M_RX_FIFO_LAST_EN;
        }
    }
    const UINT32 rxWords = m->rxt - m->rxh;
    const UINT32 wm = m->reg[SE_GENI_RX_WATERMARK_REG / 4];
    if (wm && rxWords >= wm) m->irq |= QCOM_GENI_M_RX_FIFO_WATERMARK_EN;
    const UINT32 txWm = m->reg[SE_GENI_TX_WATERMARK_REG / 4];
    if (m->txOps && txWm && m->txn <= txWm) m->irq |= QCOM_GENI_M_TX_FIFO_WATERMARK_EN;
    if ((!m->txOps || m->txLeft == 0) && (!m->rxOps || m->rxLeft == 0)) {
        m->irq |= QCOM_GENI_M_CMD_DONE_EN;
        m->active = 0;
        if (!m->frameApplied) {
            m->frameApplied = 1;
            m->frameCount++;
            m->lastLen = m->frameLen;
            hxChipApply(m);
        }
    }
}

static UINT32 simRead(void *ctx, UINT32 off)
{
    Sim *m = (Sim *)ctx;
    switch (off) {
    case SE_GENI_FW_REVISION: return m->fwRev;
    case SE_GENI_IF_DISABLE: return m->ifDisable;
    case SE_GENI_HW_PARAM_0: return m->hwParam0;
    case SE_GENI_STATUS: return m->active ? 1u : 0u;
    case SE_GENI_M_IRQ_STATUS: tick(m); return m->irq;
    case SE_GENI_RX_FIFO_STATUS: {
        const UINT32 words = m->rxt - m->rxh;
        UINT32 st = words;
        if ((m->irq & QCOM_GENI_M_RX_FIFO_LAST_EN) && words <= 1)
            st |= QCOM_GENI_RX_FIFO_LAST | (m->lastValid << QCOM_GENI_RX_FIFO_LAST_VALID_SHIFT);
        return st;
    }
    case SE_GENI_TX_FIFO_STATUS: return m->txn;
    case SE_GENI_RX_FIFOn: return m->rxh < m->rxt ? m->rxq[m->rxh++ % RXQ_WORDS] : 0u;
    default: return m->reg[off / 4];
    }
}

static void simWrite(void *ctx, UINT32 off, UINT32 v)
{
    Sim *m = (Sim *)ctx;
    switch (off) {
    case SE_GENI_M_IRQ_CLEAR: m->irq &= ~v; return;
    case SE_GENI_M_CMD_CTRL_REG:
        if (v & QCOM_GENI_M_CMD_CANCEL) {
            m->writesCancel++;
            if (!m->stuck) m->irq |= QCOM_GENI_M_CMD_CANCEL_EN;
        }
        if (v & QCOM_GENI_M_CMD_ABORT) {
            m->writesAbort++;
            m->irq |= QCOM_GENI_M_CMD_ABORT_EN;
            m->active = 0;
        }
        return;
    case SE_GENI_TX_FIFOn:
        if (m->txn >= FIFO_DEPTH) { m->irq |= QCOM_GENI_M_TX_FIFO_WR_ERR_EN; return; }
        m->txq[m->txn++] = v;
        return;
    case SE_GENI_M_CMD0: {
        m->lastCmd0 = v;
        const UINT32 op = v >> QCOM_GENI_M_OPCODE_SHIFT;
        CHECK(op == QCOM_GENI_M_CMD_TX_ONLY || op == QCOM_GENI_M_CMD_RX_ONLY ||
              op == QCOM_GENI_M_CMD_TX_RX);
        m->txOps = (op == QCOM_GENI_M_CMD_TX_ONLY || op == QCOM_GENI_M_CMD_TX_RX);
        m->rxOps = (op == QCOM_GENI_M_CMD_RX_ONLY || op == QCOM_GENI_M_CMD_TX_RX);
        m->txTotal = m->txLeft = m->txOps ? m->reg[SE_GENI_TX_TRANS_LEN / 4] : 0;
        m->rxTotal = m->rxLeft = m->rxOps ? m->reg[SE_GENI_RX_TRANS_LEN / 4] : 0;
        m->active = 1;
        m->txn = 0;
        m->txWordBytes = 0;
        m->rxh = m->rxt = 0;
        m->curWord = m->curBytes = m->lastValid = 0;
        m->frameLen = 0;
        m->frameApplied = 0;
        return;
    }
    default: m->reg[off / 4] = v; return;
    }
}

static UINT32 wrapRead(void *ctx, UINT32 off)
{
    Sim *m = (Sim *)ctx;
    CHECK(off == QUPV3_HW_VER_REG);
    return m->wrapVer;
}

static void wrapWrite(void *ctx, UINT32 off, UINT32 v)
{
    (void)ctx; (void)off; (void)v;
    fail("the QUP wrapper must never be written", __LINE__);
}

/* ---------------------------------------------------------------------------------------------
 * The engine Hx83121.c drives: the real QcomGeniSpi over the register model
 * ------------------------------------------------------------------------------------------- */
static Sim gSim;
static QcomGeniSpi gEngine;

static void engineUp(void)
{
    hxReset(&gSim);
    memset(&gEngine, 0, sizeof gEngine);
    gEngine.se = (QcomGeniIo){&gSim, simRead, simWrite};
    gEngine.wrapper = (QcomGeniIo){&gSim, wrapRead, wrapWrite};
    gEngine.pollLimit = 4000;
    CHECK(qcom_geni_spi_init(&gEngine) == 0);
    CHECK(qcom_geni_spi_set_clock(&gEngine, 4000000u, 100000000u, 0u) == 0);
    CHECK(qcom_geni_spi_setup(&gEngine, DAGU_TOUCH_SPI_MODE, DAGU_TOUCH_SPI_CS) == 0);
}

/* One 68-byte event packet with `points` fingers and a valid checksum. The unused slots are
 * filled with 0xFFFF the way a controller reports a slot that holds no finger: a slot reading
 * 0,0 passes Hx83121.c's bounds check and would be reported as a finger at the origin (the
 * frame's count is what a caller must trust -- see the quirk test below). */
static void buildPacket(UINT8 *pkt, UINT32 points, UINT32 baseX, UINT32 baseY)
{
    memset(pkt, 0, 68);
    for (UINT32 i = points; i < HX83121_MAX_POINTS; ++i) {
        pkt[4u * i + 0u] = 0xffu;
        pkt[4u * i + 1u] = 0xffu;
        pkt[4u * i + 2u] = 0xffu;
        pkt[4u * i + 3u] = 0xffu;
    }
    for (UINT32 i = 0; i < points && i < HX83121_MAX_POINTS; ++i) {
        const UINT16 x = (UINT16)(baseX + i * 100u), y = (UINT16)(baseY + i * 50u);
        pkt[4u * i + 0u] = (UINT8)(x >> 8);
        pkt[4u * i + 1u] = (UINT8)(x & 0xffu);
        pkt[4u * i + 2u] = (UINT8)(y >> 8);
        pkt[4u * i + 3u] = (UINT8)(y & 0xffu);
        pkt[40u + i] = (UINT8)(10u + i);
    }
    pkt[52] = (UINT8)points;
    UINT8 sum = 0;
    for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + pkt[i]);
    pkt[67] = (UINT8)(0u - sum);                 // sum(packet) & 0xFF == 0
}

static void fixPacketSum(UINT8 *pkt)
{
    UINT8 sum = 0;
    for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + pkt[i]);
    pkt[67] = (UINT8)(0u - sum);
}

/* ---------------------------------------------------------------------------------------------
 * Tests
 * ------------------------------------------------------------------------------------------- */
static void testProbe(void)
{
    UINT8 id[4] = {0xde, 0xad, 0xbe, 0xef};

    // An awake controller: the liveness read, the address latch, the read control, the ID read.
    engineUp();
    CHECK(hx83121_probe(&gEngine, id) == 0);
    CHECK(id[0] == 0x00u && id[1] == 0x1au && id[2] == 0x12u && id[3] == 0x83u);
    CHECK(gSim.frameCount == 4u);                // F3 13, F2 00 <addr>, F2 0C, F3 08
    CHECK(gSim.chip.latchedAddr == 0x900000d0u);
    CHECK(gSim.chip.safeLowWrites == 0u && gSim.chip.safeHighWrites == 0u);
    CHECK(gSim.chip.readCtl == 0x00u);
    CHECK(gSim.writesCancel == 0u && gSim.writesAbort == 0u);

    // A sleeping controller: the first ID read answers zeros, so the probe writes the safe-mode
    // password (F2 31 27, F2 32 95), reads the ID again and then soft-exits safe mode.
    engineUp();
    gSim.chip.sleeping = 1;
    CHECK(hx83121_probe(&gEngine, id) == 0);
    CHECK(id[3] == 0x83u);
    CHECK(gSim.chip.sleeping == 0);
    CHECK(gSim.chip.safeLowWrites == 2u && gSim.chip.safeHighWrites == 2u);  // enter + exit
    CHECK(gSim.chip.safeLow == 0x00u && gSim.chip.safeHigh == 0x00u);        // soft exit last
    // 11 frames: liveness, ID(a) = latch + control + read, 31, 32, ID(b), 31, 32.
    CHECK(gSim.frameCount == 11u);
    CHECK(gSim.chip.latchedAddr == 0x900000d0u);

    // A controller that is not an HX83121A: the probe reports NODEV and still hands back the ID.
    engineUp();
    gSim.chip.id[3] = 0x81u;
    CHECK(hx83121_probe(&gEngine, id) == GENI_ERR_NODEV);
    CHECK(id[3] == 0x81u);
    // The second read also fails, so the safe-mode path ran to completion.
    CHECK(gSim.chip.safeLowWrites == 2u && gSim.chip.safeHighWrites == 2u);

    // Argument guards.
    engineUp();
    CHECK(hx83121_probe(NULL, id) == GENI_ERR_PARAM);
    CHECK(hx83121_probe(&gEngine, NULL) == GENI_ERR_PARAM);
    CHECK(gSim.frameCount == 0u);

    // A bus that stops answering: the transfer fails, so the probe reports the error instead of
    // pretending the chip is there, and the engine recovers for the next caller.
    engineUp();
    gSim.stuck = 1;
    CHECK(hx83121_probe(&gEngine, id) < 0);
    CHECK(gSim.writesCancel == 1u);
    gSim.stuck = 0;
    gSim.irq = 0;
    CHECK(hx83121_probe(&gEngine, id) == 0);
}

static void testFrameDecode(void)
{
    HxTouchFrame frame;

    // Two fingers: count, rawSel, the coordinates and the width bytes.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    memset(&frame, 0xff, sizeof frame);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 2u);
    CHECK(frame.rawSel == 0u);
    CHECK(frame.points[0].down == 1u);
    CHECK(frame.points[0].x == 1000u && frame.points[0].y == 2000u && frame.points[0].w == 10u);
    CHECK(frame.points[0].id == 1u);                   // slot 0 is contact id 1, never 0
    CHECK(frame.points[1].down == 1u);
    CHECK(frame.points[1].x == 1100u && frame.points[1].y == 2050u && frame.points[1].w == 11u);
    CHECK(frame.points[1].id == 2u);
    for (UINT32 i = 2; i < HX83121_MAX_POINTS; ++i) {
        CHECK(frame.points[i].down == 0u);
        CHECK(frame.points[i].id == 0u);               // empty slots keep the reserved id 0
    }
    // The fetch is one F3 30 00 frame plus the 68 payload bytes.
    CHECK(gSim.lastLen == 3u + HX83121_EVENT_LEN);
    CHECK(gSim.frame[0] == 0xF3u && gSim.frame[1] == 0x30u && gSim.frame[2] == 0x00u);

    // A release packet: the count byte is 0xFF, which is a valid frame with no fingers.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 0u, 0u, 0u);
    gSim.chip.eventPacket[52] = 0xFFu;
    {
        UINT8 sum = 0;
        for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + gSim.chip.eventPacket[i]);
        gSim.chip.eventPacket[67] = (UINT8)(0u - sum);
    }
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 0u);
    for (UINT32 i = 0; i < HX83121_MAX_POINTS; ++i) CHECK(frame.points[i].down == 0u);

    // An all-zero packet is not a frame (a silent bus is not a release).
    engineUp();
    memset(gSim.chip.eventPacket, 0, sizeof gSim.chip.eventPacket);
    memset(&frame, 0xf0, sizeof frame);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 0);
    CHECK(frame.count == 0u);

    // A packet whose checksum does not add up is rejected.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 3u, 500u, 600u);
    gSim.chip.eventPacket[67] ^= 0x01u;
    CHECK(hx83121_read_frame(&gEngine, &frame) == 0);

    // A coordinate outside the panel is not a finger, even inside a valid packet.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 3u, 10u, 10u);
    gSim.chip.eventPacket[4u * 2u + 0u] = 0xffu;      // x of finger 3 above DAGU_TOUCH_MAX_X
    gSim.chip.eventPacket[4u * 2u + 1u] = 0xffu;
    {
        UINT8 sum = 0;
        for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + gSim.chip.eventPacket[i]);
        gSim.chip.eventPacket[67] = (UINT8)(0u - sum);
    }
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 3u);                          // the packet still reports three
    CHECK(frame.points[0].down == 1u && frame.points[1].down == 1u);
    CHECK(frame.points[2].down == 0u);                 // but only two are usable
    CHECK(frame.points[2].x == 0u && frame.points[2].y == 0u);

    // The count nibble can be wider than the usable slots; every slot still starts cleared.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 100u, 200u);
    gSim.chip.eventPacket[52] = 0x0Au;
    {
        UINT8 sum = 0;
        for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + gSim.chip.eventPacket[i]);
        gSim.chip.eventPacket[67] = (UINT8)(0u - sum);
    }
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 10u);
    CHECK(frame.rawSel == 0u);
    for (UINT32 i = 1; i < HX83121_MAX_POINTS; ++i) CHECK(frame.points[i].down == 0u);

    // rawSel is the high nibble of the count byte and is reported, not rejected.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 7u, 8u);
    gSim.chip.eventPacket[52] = 0x51u;
    {
        UINT8 sum = 0;
        for (UINT32 i = 0; i < 67u; ++i) sum = (UINT8)(sum + gSim.chip.eventPacket[i]);
        gSim.chip.eventPacket[67] = (UINT8)(0u - sum);
    }
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.rawSel == 5u && frame.count == 1u);

    // A count byte of 0x00 (low nibble zero) is an all-up frame even when stale slot bytes are
    // present: no residual coordinate may be decoded as a finger.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    gSim.chip.eventPacket[52] = 0x00u;
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 0u);
    for (UINT32 i = 0; i < HX83121_MAX_POINTS; ++i) {
        CHECK(frame.points[i].down == 0u);
        CHECK(frame.points[i].x == 0u && frame.points[i].y == 0u);
        CHECK(frame.points[i].id == 0u);
    }

    // Argument guards.
    engineUp();
    CHECK(hx83121_read_frame(NULL, &frame) == GENI_ERR_PARAM);
    CHECK(hx83121_read_frame(&gEngine, NULL) == GENI_ERR_PARAM);
    CHECK(gSim.frameCount == 0u);

    // A failed transfer is reported as an error, not as "no frame".
    engineUp();
    gSim.stuck = 1;
    CHECK(hx83121_read_frame(&gEngine, &frame) < 0);
    CHECK(gSim.writesCancel == 1u);
    gSim.stuck = 0;
    gSim.irq = 0;
    CHECK(hx83121_read_frame(&gEngine, &frame) == 0);   // an all-zero packet: valid bus, no frame
}

/* Models IOHIDEventDriver's contact state keyed by Contact Identifier for an HID Report ID 3 payload. Every
 * report carries all ten finger records (active, tip-up and idle); the walk covers all ten slots, not only
 * the first `entries` of them, because the driver sees every record. A down entry for an identifier not
 * previously down begins a contact, and a tip-up entry (or an identifier previously down and now absent)
 * lifts it. All ten identifiers must be distinct and in 1..10; 0 must never appear in any slot. */
static void dispatchHidReport(const UINT8 *report, BOOL down[DAGU_TOUCH_HID_FINGERS + 1u], UINT32 *begins,
                              UINT32 *lifts)
{
    BOOL current[DAGU_TOUCH_HID_FINGERS + 1u] = {false};
    BOOL seen[DAGU_TOUCH_HID_FINGERS + 1u] = {false};
    for (UINT32 e = 0u; e < DAGU_TOUCH_HID_FINGERS; e++) {
        const UINT8 *finger = report + 1u + e * 6u;
        const UINT32 id = finger[1];
        CHECK(id >= 1u && id <= DAGU_TOUCH_HID_FINGERS);
        CHECK(!seen[id]);                             // ten slots, ten distinct identifiers (a permutation)
        seen[id] = true;
        if (finger[0] & 0x01u) {
            if (!down[id]) (*begins)++;
            current[id] = true;
        }
    }
    for (UINT32 id = 1u; id <= DAGU_TOUCH_HID_FINGERS; id++) {
        if (down[id] && !current[id]) (*lifts)++;
        down[id] = current[id];
    }
}

/* P0-1: active slots carry Contact Identifier slot + 1 (1..10), and the idle slots carry the identifiers
 * that report has not used yet, so all ten slots are a permutation of 1..10. Apple's IOHIDEventDriver keys
 * its per-contact state by that identifier, so with the old 0-based ids (or 0 in every idle slot) the first
 * report began and instantly lifted the same contact. */
static void testContactIds(void)
{
    HxTouchFrame frame;
    DaguHidTouchState state = {};
    DaguHidTouchState next = {};
    UINT8 report[DAGU_TOUCH_HID_REPORT_BYTES];
    UINT32 tips = 0;
    BOOL down[DAGU_TOUCH_HID_FINGERS + 1u] = {false};
    UINT32 begins = 0;
    UINT32 lifts = 0;

    // First report, one finger: slot 0 is id 1 at (1000, 2000) and slots 1..9 are idle (up, origin)
    // carrying the remaining identifiers 2..10, in order.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 1000u, 2000u);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 1u);
    CHECK(frame.points[0].down == 1u && frame.points[0].id == 1u);
    for (UINT32 i = 1u; i < HX83121_MAX_POINTS; i++) {
        CHECK(frame.points[i].down == 0u);
        CHECK(frame.points[i].id == 0u);
    }
    BOOL active[HX83121_MAX_POINTS + 1u] = {false};
    for (UINT32 i = 0u; i < HX83121_MAX_POINTS; i++) {
        if (!frame.points[i].down) continue;
        const UINT32 id = frame.points[i].id;
        CHECK(id >= 1u && id <= HX83121_MAX_POINTS);
        CHECK(!active[id]);                          // unique contact ids inside one report
        active[id] = true;
    }

    // Pack and feed the ID-keyed state machine: exactly one begin, zero lifts.
    memset(report, 0, sizeof report);
    CHECK(dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips) == 1u);
    CHECK(report[1] == 0x03u && report[2] == 1u);
    {
        BOOL seenId[DAGU_TOUCH_HID_FINGERS + 1u] = {false};
        for (UINT32 e = 0u; e < DAGU_TOUCH_HID_FINGERS; e++) {
            const UINT8 *finger = report + 1u + e * 6u;
            const UINT32 id = finger[1];
            CHECK(id >= 1u && id <= DAGU_TOUCH_HID_FINGERS);
            CHECK(!seenId[id]);                       // all ten slots are a permutation of 1..10
            seenId[id] = true;
            if (e > 0u) {
                CHECK(finger[0] == 0x00u);            // idle: TipSwitch=0, TouchValid=0
                CHECK(finger[1] == (UINT8)(e + 1u));  // the unused identifiers in order
                CHECK(finger[2] == 0u && finger[3] == 0u && finger[4] == 0u && finger[5] == 0u);
            }
        }
    }
    dispatchHidReport(report, down, &begins, &lifts);
    // The 10-slot walk still sees only the one down record: one begin, no lift.
    CHECK(begins == 1u && lifts == 0u);
    CHECK(down[1] && !down[0]);
    state = next;

    // Two fingers: ids 1 and 2, one more begin, still no lift.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.points[0].id == 1u && frame.points[1].id == 2u);
    memset(report, 0, sizeof report);
    CHECK(dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips) == 2u);
    CHECK(tips == 0u);
    dispatchHidReport(report, down, &begins, &lifts);
    CHECK(begins == 2u && lifts == 0u);
    state = next;

    // Release frame (count 0xFF): the packer emits one explicit tip-up per identifier and the ID-keyed state
    // machine lifts both contacts, with no new begin.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    gSim.chip.eventPacket[52] = 0xFFu;
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 0u);
    memset(report, 0, sizeof report);
    CHECK(dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips) == 2u);
    CHECK(tips == 2u);
    CHECK((report[1] & 0x01u) == 0u && report[2] == 1u);
    CHECK((report[1 + 6] & 0x01u) == 0u && report[2 + 6] == 2u);
    dispatchHidReport(report, down, &begins, &lifts);
    CHECK(begins == 2u && lifts == 2u);
    CHECK(!down[1] && !down[2]);
    CHECK(next.count == 0u);
}

/* P0-2: the vendor coordinate window is panel max + 7 (12807 / 20487), and normalise() clamps the slack region
 * to the HID logical maximum instead of overflowing. 12808 / 20488 are outside the window and drop that slot. */
static void testEdgeCoordinates(void)
{
    HxTouchFrame frame;

    // 12807 / 20487: accepted, flagged as an over-edge hit, and clamped to 32767 in the report.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 0u, 0u);
    gSim.chip.eventPacket[0] = (UINT8)(12807u >> 8);
    gSim.chip.eventPacket[1] = (UINT8)(12807u & 0xffu);
    gSim.chip.eventPacket[2] = (UINT8)(20487u >> 8);
    gSim.chip.eventPacket[3] = (UINT8)(20487u & 0xffu);
    fixPacketSum(gSim.chip.eventPacket);
    memset(&frame, 0xff, sizeof frame);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 1u);
    CHECK(frame.points[0].down == 1u && frame.points[0].id == 1u);
    CHECK(frame.points[0].x == 12807u && frame.points[0].y == 20487u);
    CHECK(frame.overEdge == 1u);
    CHECK(dagu_hid_normalise(12807u, DAGU_TOUCH_MAX_X) == 32767u);
    CHECK(dagu_hid_normalise(20487u, DAGU_TOUCH_MAX_Y) == 32767u);
    CHECK(dagu_hid_normalise(12800u, DAGU_TOUCH_MAX_X) == 32767u);
    CHECK(dagu_hid_normalise(20480u, DAGU_TOUCH_MAX_Y) == 32767u);
    CHECK(dagu_hid_normalise(0u, DAGU_TOUCH_MAX_X) == 0u);
    {
        DaguHidTouchState state = {};
        DaguHidTouchState next = {};
        UINT8 report[DAGU_TOUCH_HID_REPORT_BYTES];
        UINT32 tips = 0;
        memset(report, 0, sizeof report);
        CHECK(dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips) == 1u);
        CHECK(report[3] == 0xffu && report[4] == 0x7fu);   // x = 32767 little endian
        CHECK(report[5] == 0xffu && report[6] == 0x7fu);   // y = 32767
    }

    // 12800 / 20480 exactly is inside the slack region and still an active finger.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 0u, 0u);
    gSim.chip.eventPacket[0] = (UINT8)(12800u >> 8);
    gSim.chip.eventPacket[1] = (UINT8)(12800u & 0xffu);
    gSim.chip.eventPacket[2] = (UINT8)(20480u >> 8);
    gSim.chip.eventPacket[3] = (UINT8)(20480u & 0xffu);
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.points[0].down == 1u && frame.overEdge == 1u);

    // 12808 is outside the window: the slot is dropped, the frame itself is still valid.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 0u, 0u);
    gSim.chip.eventPacket[0] = (UINT8)(12808u >> 8);
    gSim.chip.eventPacket[1] = (UINT8)(12808u & 0xffu);
    gSim.chip.eventPacket[2] = (UINT8)(20480u >> 8);
    gSim.chip.eventPacket[3] = (UINT8)(20480u & 0xffu);
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 1u);
    CHECK(frame.points[0].down == 0u && frame.points[0].id == 0u);
    CHECK(frame.points[0].x == 0u && frame.points[0].y == 0u);
    CHECK(frame.overEdge == 0u);

    // 20488 is outside the window as well.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 1u, 0u, 0u);
    gSim.chip.eventPacket[0] = (UINT8)(12800u >> 8);
    gSim.chip.eventPacket[1] = (UINT8)(12800u & 0xffu);
    gSim.chip.eventPacket[2] = (UINT8)(20488u >> 8);
    gSim.chip.eventPacket[3] = (UINT8)(20488u & 0xffu);
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.points[0].down == 0u && frame.overEdge == 0u);
}

/* P0-2: a count byte whose low nibble is zero is an all-up frame even when stale coordinates remain in the
 * slot bytes (0x00 is not 0xFF, but it must not decode a residual finger). */
static void testCountZeroRelease(void)
{
    HxTouchFrame frame;

    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    gSim.chip.eventPacket[52] = 0x00u;               // count 0 with residual coordinates in slots 0 and 1
    fixPacketSum(gSim.chip.eventPacket);
    memset(&frame, 0xff, sizeof frame);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.count == 0u);
    for (UINT32 i = 0u; i < HX83121_MAX_POINTS; i++) {
        CHECK(frame.points[i].down == 0u);
        CHECK(frame.points[i].id == 0u);
        CHECK(frame.points[i].x == 0u && frame.points[i].y == 0u);
    }

    // High nibble (rawSel) is preserved when the low nibble is zero: 0x10 -> rawSel 1, count 0, all up.
    engineUp();
    buildPacket(gSim.chip.eventPacket, 2u, 1000u, 2000u);
    gSim.chip.eventPacket[52] = 0x10u;
    fixPacketSum(gSim.chip.eventPacket);
    CHECK(hx83121_read_frame(&gEngine, &frame) == 1);
    CHECK(frame.rawSel == 1u && frame.count == 0u);
    for (UINT32 i = 0u; i < HX83121_MAX_POINTS; i++) CHECK(frame.points[i].down == 0u);
}

/* P0-3: the pure report packer only changes the committed state when the caller copies `next` (i.e. after
 * submitReport succeeded), and an empty frame (dagu_hid_touch_release_all) lifts every finger at its last
 * reported position. */
static void testHidPackAndLift(void)
{
    HxTouchFrame frame = {};
    DaguHidTouchState state = {};
    DaguHidTouchState next = {};
    UINT8 report[DAGU_TOUCH_HID_REPORT_BYTES];
    UINT32 tips = 0;

    // First finger id 1.
    frame.count = 1u;
    frame.points[0].down = 1u;
    frame.points[0].id = 1u;
    frame.points[0].x = 6400u;
    frame.points[0].y = 10240u;
    memset(report, 0, sizeof report);
    UINT32 slot = dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips);
    CHECK(slot == 1u && tips == 0u);
    CHECK(next.count == 1u && next.id[0] == 1);
    CHECK(next.x[0] == dagu_hid_normalise(6400u, DAGU_TOUCH_MAX_X));
    CHECK(state.count == 0u && state.id[0] == 0);     // pure: `prev` untouched, so a failed submit keeps it

    // A failed submit does not commit: retrying from the same state rebuilds the identical report.
    UINT8 retry[DAGU_TOUCH_HID_REPORT_BYTES];
    DaguHidTouchState retryNext = {};
    UINT32 retryTips = 0;
    memset(retry, 0, sizeof retry);
    CHECK(dagu_hid_touch_pack(&state, &frame, retry, sizeof retry, &retryNext, &retryTips) == 1u);
    CHECK(memcmp(report, retry, sizeof report) == 0);
    CHECK(memcmp(&next, &retryNext, sizeof next) == 0);
    state = next;                                     // only a successful submit commits

    // Add a second finger id 2 (x 12800 clamps to 32767): two down entries, no tip-ups.
    frame.count = 2u;
    frame.points[1].down = 1u;
    frame.points[1].id = 2u;
    frame.points[1].x = 12800u;
    frame.points[1].y = 0u;
    memset(report, 0, sizeof report);
    slot = dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips);
    CHECK(slot == 2u && tips == 0u);
    CHECK(report[7] == 0x03u && report[8] == 2u);      // second entry id 2
    CHECK(report[9] == 0xffu && report[10] == 0x7fu);  // x = 32767
    state = next;

    // Finger 1 lifts while finger 2 sits in slot 0: matched by identifier, entry 0 is finger 2 down and entry
    // 1 is an explicit tip-up for id 1 at its last reported position.
    frame = {};
    frame.count = 1u;
    frame.points[0].down = 1u;
    frame.points[0].id = 2u;
    frame.points[0].x = 6400u;
    frame.points[0].y = 10240u;
    DaguHidTouchState before = state;
    memset(report, 0, sizeof report);
    slot = dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips);
    CHECK(slot == 2u && tips == 1u);
    CHECK(report[1] == 0x03u && report[2] == 2u);      // finger 2 down
    CHECK(report[7] == 0x02u && report[8] == 1u);      // tip-up for finger 1
    CHECK(report[9] == (UINT8)(before.x[0] & 0xffu) && report[10] == (UINT8)(before.x[0] >> 8));
    CHECK(report[1u + DAGU_TOUCH_HID_FINGERS * 6u] == 2u);
    CHECK(memcmp(&state, &before, sizeof before) == 0); // still uncommitted
    state = next;

    // release_all: an empty frame (all slots down 0) lifts the remaining finger and clears the state.
    frame = {};
    memset(report, 0, sizeof report);
    slot = dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips);
    CHECK(slot == 1u && tips == 1u);
    CHECK(report[1] == 0x02u && report[2] == 2u);
    CHECK(next.count == 0u);
    for (UINT32 i = 0u; i < DAGU_TOUCH_HID_FINGERS; i++) CHECK(next.id[i] == 0 && next.x[i] == 0u && next.y[i] == 0u);
    state = next;
    // With nothing down a second empty frame is a no-op (no report to send).
    memset(report, 0, sizeof report);
    CHECK(dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips) == 0u);

    // An active slot carrying the reserved id 0 is dropped, and duplicate ids collapse to one entry.
    frame = {};
    frame.points[0].down = 1u; frame.points[0].id = 0u; frame.points[0].x = 100u; frame.points[0].y = 100u;
    frame.points[1].down = 1u; frame.points[1].id = 5u; frame.points[1].x = 200u; frame.points[1].y = 200u;
    frame.points[2].down = 1u; frame.points[2].id = 5u; frame.points[2].x = 300u; frame.points[2].y = 300u;
    memset(report, 0, sizeof report);
    slot = dagu_hid_touch_pack(&state, &frame, report, sizeof report, &next, &tips);
    CHECK(slot == 1u && tips == 0u && next.count == 1u && next.id[0] == 5);
    CHECK(report[1] == 0x03u && report[2] == 5u);
}

int main(void)
{
    testProbe();
    testFrameDecode();
    testContactIds();
    testEdgeCoordinates();
    testCountZeroRelease();
    testHidPackAndLift();
    printf("PASS: Hx83121A probe (awake, sleeping, wrong ID, dead bus) and the 68-byte event "
           "packet over the GENI SPI register model (%u checks)\n", gChecks);
    return 0;
}
