/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu CS35L41 amplifier path (package/Audio/amp).
 *
 * Two halves, both device-free:
 *   1. DaguCs35l41Core: the 32-bit big-endian codec, the DEVID mask, the 4000 mA boost
 *      field, the ASP direct-to-DAC route and the power-up/down patch order. A wrong value
 *      here is a speaker that pops, a boost that trips, or an amplifier that never enables.
 *   2. the real GENI I2C stack, linked in as C/C++ (package/_Qcom/geni: QcomGeniSe.c,
 *      QcomGeniI2c.c and QcomGeniI2cBus.cpp) against a fake serial engine: this pins the exact
 *      frame the probe issues -- a 4-byte big-endian register address write holding the stop
 *      condition, then a 4-byte read, and the 4+4 byte write form -- including the
 *      address/STOP_STRETCH bits of M_CMD0 and the FIFO word packing. Section 5 drives the state
 *      machine directly, section 5b drives the same four shapes through QcomGeniI2cBus, which is
 *      the layer DaguAudioAmpProbe.cpp actually calls (qcom_i2c_write_read / qcom_i2c_write_raw),
 *      so the per-transaction slave address the probe relies on is pinned too.
 *
 * Build/run: scripts/dagu/dagu-media-audio.py compiles the same objects with the XNU record's
 * flags, and tests/run-host-tests.sh runs this suite; the minimum is
 *   clang -std=c11 -Wall -Wextra -Werror -I package/Common -I package/Common/mmio -I package/_Qcom/geni
 *       -c package/_Qcom/geni/QcomGeniSe.c package/_Qcom/geni/QcomGeniI2c.c
 *   clang++ ... QcomGeniI2cBus.cpp DaguCs35l41Core.c audio_amp_test.cpp ...
 */
#include <cstdio>

#include "types.h"
#include "DaguCs35l41Core.h"
/* The shared GENI stack, exactly the units libDaguQcom.a builds (package/_Qcom/geni). */
#include "QcomGeniSe.h"
#include "QcomGeniI2c.h"
#include "QcomGeniI2cBus.h"

static UINT32 gFail;
static UINT32 gPass;

#define CHECK(x)                                                        \
    do {                                                                \
        if (x) {                                                        \
            ++gPass;                                                    \
        } else {                                                        \
            ++gFail;                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);    \
        }                                                               \
    } while (0)

static UINT32 IndexOf(const DaguCs35l41Step *steps, UINT32 count, UINT8 op, UINT32 reg,
                      UINT32 value)
{
    for (UINT32 i = 0; i < count; ++i) {
        if (steps[i].op == op && steps[i].reg == reg &&
            (op != DAGU_CS35L41_OP_UPDATE || steps[i].value == value)) {
            return i;
        }
    }
    return 0xFFFFFFFFu;
}

/* ---- 1. 32-bit big-endian codec ---- */
static void TestBe32()
{
    UINT8 bytes[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    dagu_cs35l41_be32_encode(bytes, 0x00123456u);
    CHECK(bytes[0] == 0x00u && bytes[1] == 0x12u && bytes[2] == 0x34u && bytes[3] == 0x56u);
    CHECK(dagu_cs35l41_be32_decode(bytes) == 0x00123456u);

    /* Register 0x00004C00 (DAC_PCM1_SRC) must go on the wire as 00 00 4C 00. */
    dagu_cs35l41_be32_encode(bytes, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    CHECK(bytes[0] == 0x00u && bytes[1] == 0x00u && bytes[2] == 0x4Cu && bytes[3] == 0x00u);

    dagu_cs35l41_be32_encode(bytes, 0u);
    CHECK(dagu_cs35l41_be32_decode(bytes) == 0u);
    dagu_cs35l41_be32_encode(bytes, 0xFFFFFFFFu);
    CHECK(bytes[0] == 0xFFu && dagu_cs35l41_be32_decode(bytes) == 0xFFFFFFFFu);

    /* Round trip of every value a register can hold, at the boundaries too. */
    const UINT32 values[] = {0x00000001u, 0x00000080u, 0x0000FF00u, 0x00800000u, 0x7FFFFFFFu,
                             0x80000000u, 0xFFFFFFFEu, DAGU_CS35L41_DEVID_EXPECTED};
    for (UINTN i = 0; i < sizeof values / sizeof values[0]; ++i) {
        dagu_cs35l41_be32_encode(bytes, values[i]);
        CHECK(dagu_cs35l41_be32_decode(bytes) == values[i]);
    }
}

/* ---- 2. DEVID mask ---- */
static void TestDevid()
{
    CHECK(dagu_cs35l41_devid_valid(DAGU_CS35L41_DEVID_EXPECTED));
    CHECK(dagu_cs35l41_devid_valid(0x00035A4Fu)); /* low nibble is outside the mask */
    CHECK(dagu_cs35l41_devid_valid(0x00035A40u));
    CHECK(!dagu_cs35l41_devid_valid(0x00035B40u));
    CHECK(!dagu_cs35l41_devid_valid(0x00035A30u));
    CHECK(!dagu_cs35l41_devid_valid(0x00000000u));
    CHECK(!dagu_cs35l41_devid_valid(0xFFFFFFFFu));
    CHECK(!dagu_cs35l41_devid_valid(0x00035A50u)); /* bits above the mask are not checked */
}

/* ---- 3. init program: boost, ASP route, slot, gain, order ---- */
static void TestInitProgram()
{
    DaguCs35l41Step full[DAGU_CS35L41_MAX_STEPS];
    const UINT32 count = dagu_cs35l41_init_program(full, DAGU_CS35L41_MAX_STEPS, 0u, 9u);
    CHECK(count > 0u && count <= DAGU_CS35L41_MAX_STEPS);

    /* Identity first: the probe reads the same two registers. */
    CHECK(full[0].op == DAGU_CS35L41_OP_READ && full[0].reg == DAGU_CS35L41_REG_DEVID);
    CHECK(full[1].op == DAGU_CS35L41_OP_READ && full[1].reg == DAGU_CS35L41_REG_REVID);

    /* Board boost 4000 mA: ((4000-1600)/50)+0x10 == 0x40. */
    const UINT32 peak = IndexOf(full, count, DAGU_CS35L41_OP_UPDATE,
                                DAGU_CS35L41_REG_BSTCVRT_PEAK_CUR,
                                DAGU_CS35L41_BST_PEAK_CUR_4000MA);
    CHECK(peak != 0xFFFFFFFFu);
    CHECK(full[peak].mask == 0x7Fu);
    CHECK(full[peak].value == 0x40u);
    CHECK(DAGU_CS35L41_BST_PEAK_CUR_4000MA == 0x40u); /* the brief's constant, restated */

    /* 1000 nH / 15 uF and internal boost. */
    const UINT32 coeff = IndexOf(full, count, DAGU_CS35L41_OP_UPDATE,
                                 DAGU_CS35L41_REG_BSTCVRT_COEFF, DAGU_CS35L41_BST_COEFF);
    CHECK(coeff != 0xFFFFFFFFu);
    CHECK(full[coeff].value == 0x2424u);
    const UINT32 slope = IndexOf(full, count, DAGU_CS35L41_OP_UPDATE,
                                 DAGU_CS35L41_REG_BSTCVRT_SLOPE_LBST,
                                 DAGU_CS35L41_BST_SLOPE_LBST);
    CHECK(slope != 0xFFFFFFFFu);
    CHECK(full[slope].value == 0x7500u);
    CHECK(IndexOf(full, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_PWR_CTRL2,
                  DAGU_CS35L41_PWR_CTRL2_BST_EN_INT) != 0xFFFFFFFFu);

    /* ASP RX1 straight into DAC PCM1: 0x08 under mask 0x7F, no Halo DSP. */
    const UINT32 src = IndexOf(full, count, DAGU_CS35L41_OP_UPDATE,
                               DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DAC_PCM1_SRC_ASPRX1);
    CHECK(src != 0xFFFFFFFFu);
    CHECK(full[src].mask == 0x7Fu);
    CHECK(full[src].value == 0x08u);

    /* Slot and gain: 0x7F clamps to 0x3F, 99 clamps to 17 (0x220 at bits 9:5). */
    DaguCs35l41Step clamped[DAGU_CS35L41_MAX_STEPS];
    const UINT32 clampedCount =
        dagu_cs35l41_init_program(clamped, DAGU_CS35L41_MAX_STEPS, 0x7Fu, 99u);
    const UINT32 slot = IndexOf(clamped, clampedCount, DAGU_CS35L41_OP_UPDATE,
                                DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, 0x3Fu);
    CHECK(slot != 0xFFFFFFFFu);
    const UINT32 gain = IndexOf(clamped, clampedCount, DAGU_CS35L41_OP_UPDATE,
                                DAGU_CS35L41_REG_AMP_GAIN_CTRL, 17u << 5);
    CHECK(gain != 0xFFFFFFFFu);
    CHECK(clamped[gain].value == 0x220u);

    /* Capacity is a hard bound, never an overrun. */
    DaguCs35l41Step small[5] = {};
    const UINT32 smallCount = dagu_cs35l41_init_program(small, 5u, 0u, 9u);
    CHECK(smallCount == 5u);
    for (UINT32 i = 0; i < smallCount; ++i) {
        CHECK(small[i].op == full[i].op && small[i].reg == full[i].reg &&
              small[i].value == full[i].value);
    }
    CHECK(dagu_cs35l41_init_program(small, 0u, 0u, 9u) == 0u);
    CHECK(dagu_cs35l41_init_program(nullptr, 5u, 0u, 9u) == 0u);

    /* IRQ1 lines are all masked before anything is enabled. */
    CHECK(IndexOf(full, count, DAGU_CS35L41_OP_WRITE, DAGU_CS35L41_REG_IRQ1_MASK1, 0) !=
          0xFFFFFFFFu);
    CHECK(IndexOf(full, count, DAGU_CS35L41_OP_WRITE, DAGU_CS35L41_REG_IRQ1_MASK4, 0) !=
          0xFFFFFFFFu);
}

/* ---- 4. pup/pdn patches and their order inside the power programs ---- */
static void TestPowerPrograms()
{
    DaguCs35l41Step patch[DAGU_CS35L41_MAX_STEPS];
    const UINT32 pupPatch = dagu_cs35l41_pup_patch_program(patch, DAGU_CS35L41_MAX_STEPS);
    CHECK(pupPatch == DAGU_CS35L41_PUP_PATCH_STEPS);
    CHECK(patch[0].op == DAGU_CS35L41_OP_WRITE &&
          patch[0].reg == DAGU_CS35L41_REG_TEST_KEY_CTL && patch[0].value == 0x55u);
    CHECK(patch[1].value == 0xAAu);
    CHECK(patch[2].reg == DAGU_CS35L41_REG_PUP_PATCH_REG && patch[2].value == 0x002F1AA0u);
    CHECK(patch[3].value == 0xCCu && patch[4].value == 0x33u);

    const UINT32 pdnPatch = dagu_cs35l41_pdn_patch_program(patch, DAGU_CS35L41_MAX_STEPS);
    CHECK(pdnPatch == DAGU_CS35L41_PDN_PATCH_STEPS);
    CHECK(patch[2].reg == DAGU_CS35L41_REG_PUP_PATCH_REG && patch[2].value == 0x002F1AA3u);

    DaguCs35l41Step up[DAGU_CS35L41_MAX_STEPS];
    const UINT32 upCount = dagu_cs35l41_pup_program(up, DAGU_CS35L41_MAX_STEPS);
    CHECK(upCount > 0u);
    /* ASP RX1 unmuted before the patch, patch before AMP_EN, GLOBAL_EN last. */
    const UINT32 rx1 = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_ENABLES,
                               DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN);
    const UINT32 patchUp = IndexOf(up, upCount, DAGU_CS35L41_OP_WRITE,
                                   DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PUP_PATCH);
    const UINT32 ampEn = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_PWR_CTRL2,
                                 DAGU_CS35L41_PWR_CTRL2_AMP_EN);
    const UINT32 globalEn = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE,
                                    DAGU_CS35L41_REG_PWR_CTRL1,
                                    DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);
    CHECK(rx1 < patchUp && patchUp < ampEn && ampEn < globalEn);
    CHECK(IndexOf(up, upCount, DAGU_CS35L41_OP_DELAY_MS, 0u, 5u) > globalEn);
    CHECK(IndexOf(up, upCount, DAGU_CS35L41_OP_READ, DAGU_CS35L41_REG_IRQ1_STATUS1, 0) !=
          0xFFFFFFFFu);
    CHECK(IndexOf(up, upCount, DAGU_CS35L41_OP_WRITE, DAGU_CS35L41_REG_IRQ1_STATUS1,
                  DAGU_CS35L41_IRQ1_PUP_DONE) != 0xFFFFFFFFu);

    DaguCs35l41Step down[DAGU_CS35L41_MAX_STEPS];
    const UINT32 downCount = dagu_cs35l41_pdn_program(down, DAGU_CS35L41_MAX_STEPS);
    CHECK(downCount > 0u);
    /* GLOBAL_EN off first, then AMP_EN off, then the pdn patch, then ASP RX1 muted. */
    const UINT32 globalOff = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                     DAGU_CS35L41_REG_PWR_CTRL1, 0u);
    const UINT32 ampOff = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                  DAGU_CS35L41_REG_PWR_CTRL2, 0u);
    const UINT32 patchDown = IndexOf(down, downCount, DAGU_CS35L41_OP_WRITE,
                                     DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PDN_PATCH);
    const UINT32 rx1Off = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                  DAGU_CS35L41_REG_SP_ENABLES, 0u);
    CHECK(globalOff < ampOff && ampOff < patchDown && patchDown < rx1Off);
    CHECK(down[0].op == DAGU_CS35L41_OP_UPDATE && down[0].reg == DAGU_CS35L41_REG_PWR_CTRL1 &&
          down[0].value == 0u);

    DaguCs35l41Step status[DAGU_CS35L41_MAX_STEPS];
    const UINT32 statusCount = dagu_cs35l41_status_program(status, DAGU_CS35L41_MAX_STEPS);
    CHECK(statusCount == 4u);
    CHECK(status[0].reg == DAGU_CS35L41_REG_DEVID && status[1].reg == DAGU_CS35L41_REG_REVID);
}

/* ---- 5. the real QcomGeniI2c state machine against a fake serial engine ---- */

namespace {

/* The fake GENI window is 16 KiB; CS35L41 registers live far above it, so the few that the
 * probe uses are kept in a tiny (register, value) table instead. */
struct AmpRegister {
    UINT32 reg;
    UINT32 value;
};

struct FakeSe {
    UINT32 regs[0x1000u / 4u];
    AmpRegister ampRegs[64];
    UINT32 ampRegCount;
    UINT32 txLen;
    UINT32 rxLen;
    UINT8 cmd[16];
    UINT32 cmdCount;
    UINT32 txNeedWords;
    UINT32 txGotWords;
    UINT32 rxAvailWords;
    UINT32 rxPopped;
    UINT8 rxBytes[8];
    UINT32 rxByteCount;
    UINT32 irq;
    UINT32 cmdOp;
    UINT32 writes;
    BOOL holdSeen;
    UINT32 addressSeen;
};

void FakeSetAmp(FakeSe *se, UINT32 reg, UINT32 value)
{
    for (UINT32 i = 0; i < se->ampRegCount; ++i) {
        if (se->ampRegs[i].reg == reg) {
            se->ampRegs[i].value = value;
            return;
        }
    }
    if (se->ampRegCount < sizeof se->ampRegs / sizeof se->ampRegs[0]) {
        se->ampRegs[se->ampRegCount].reg = reg;
        se->ampRegs[se->ampRegCount].value = value;
        ++se->ampRegCount;
    }
}

UINT32 FakeGetAmp(FakeSe *se, UINT32 reg)
{
    for (UINT32 i = 0; i < se->ampRegCount; ++i) {
        if (se->ampRegs[i].reg == reg) return se->ampRegs[i].value;
    }
    if (reg == DAGU_CS35L41_REG_DEVID) return DAGU_CS35L41_DEVID_EXPECTED;
    if (reg == DAGU_CS35L41_REG_REVID) return 0x000000A0u;
    return 0u;
}

UINT32 FakeRead(void *ctx, UINT32 reg)
{
    FakeSe *se = static_cast<FakeSe *>(ctx);
    switch (reg) {
    case SE_GENI_FW_REVISION:
        return (UINT32)QCOM_GENI_PROTO_I2C << 8;
    case SE_GENI_IF_DISABLE:
        return 0u;
    case SE_GENI_SER_M_CLK_CFG:
        return 1u;
    case SE_I2C_SCL_COUNTERS:
        return 0x00123456u;
    case SE_GENI_HW_PARAM_0:
    case SE_GENI_HW_PARAM_1:
        return 16u << 16;
    case SE_GENI_M_IRQ_STATUS:
        return se->irq;
    case SE_GENI_TX_FIFO_STATUS:
        return 0u;
    case SE_GENI_RX_FIFO_STATUS:
        return se->rxAvailWords;
    case SE_GENI_RX_FIFOn: {
        if (se->rxAvailWords == 0u) return 0u;
        --se->rxAvailWords;
        const UINT32 base = se->rxPopped++ * 4u;
        UINT32 word = 0u;
        for (UINT32 k = 0; k < 4u && base + k < se->rxByteCount; ++k) {
            word |= (UINT32)se->rxBytes[base + k] << (8u * k);
        }
        return word;
    }
    default:
        return se->regs[(reg / 4u) % (0x1000u / 4u)];
    }
}

void FakeWrite(void *ctx, UINT32 reg, UINT32 value)
{
    FakeSe *se = static_cast<FakeSe *>(ctx);
    switch (reg) {
    case SE_GENI_M_IRQ_CLEAR:
        se->irq &= ~value;
        return;
    case SE_GENI_TX_TRANS_LEN:
        se->txLen = value;
        return;
    case SE_GENI_RX_TRANS_LEN:
        se->rxLen = value;
        return;
    case SE_GENI_M_CMD0:
        se->cmdOp = (value >> 27) & 0x7u;
        se->addressSeen = (value >> 9) & 0xFFu;
        if (se->cmdOp == QCOM_GENI_I2C_OP_WRITE) {
            se->holdSeen = (value & QCOM_GENI_I2C_STOP_STRETCH) != 0u;
            se->txNeedWords = (se->txLen + 3u) / 4u;
            se->txGotWords = 0u;
            se->cmdCount = 0u;
            se->irq |= QCOM_GENI_M_TX_FIFO_WATERMARK_EN;
        } else if (se->cmdOp == QCOM_GENI_I2C_OP_READ) {
            const UINT32 reg32 = dagu_cs35l41_be32_decode(se->cmd);
            const UINT32 v = FakeGetAmp(se, reg32);
            se->rxBytes[0] = (UINT8)(v >> 24);
            se->rxBytes[1] = (UINT8)(v >> 16);
            se->rxBytes[2] = (UINT8)(v >> 8);
            se->rxBytes[3] = (UINT8)v;
            se->rxByteCount = se->rxLen ? se->rxLen : 4u;
            se->rxAvailWords = (se->rxByteCount + 3u) / 4u;
            se->rxPopped = 0u;
            se->irq |= QCOM_GENI_M_CMD_DONE_EN;
        }
        return;
    case SE_GENI_TX_FIFOn:
        for (UINT32 k = 0; k < 4u; ++k) {
            if (se->cmdCount < sizeof se->cmd) {
                se->cmd[se->cmdCount++] = (UINT8)(value >> (8u * k));
            }
        }
        ++se->txGotWords;
        se->irq |= QCOM_GENI_M_TX_FIFO_WATERMARK_EN;
        if (se->txGotWords >= se->txNeedWords) {
            se->irq |= QCOM_GENI_M_CMD_DONE_EN;
            /* A 4+4 byte write is a register write; a 4-byte one is a read's command. */
            if (se->cmdOp == QCOM_GENI_I2C_OP_WRITE && se->txLen == 8u) {
                const UINT32 writeReg = dagu_cs35l41_be32_decode(se->cmd);
                const UINT32 writeValue = dagu_cs35l41_be32_decode(se->cmd + 4);
                FakeSetAmp(se, writeReg, writeValue);
                ++se->writes;
            }
        }
        return;
    default:
        se->regs[(reg / 4u) % (0x1000u / 4u)] = value;
        return;
    }
}

UINT32 Pump(QcomGeniI2c *geni)
{
    for (UINT32 step = 0; step < 2000u; ++step) {
        if (!qcom_geni_i2c_busy(geni)) return QcomGeniI2cDone;
        const INT32 result = qcom_geni_i2c_poll(geni);
        if (result == QcomGeniI2cDone) return (UINT32)QcomGeniI2cDone;
        if (result == QcomGeniI2cFailed) return (UINT32)QcomGeniI2cFailed;
    }
    return (UINT32)QcomGeniI2cErrTimeout;
}

}  // namespace

static void TestGeni4ByteFrames()
{
    FakeSe se = {};
    QcomGeniI2c geni;
    const QcomGeniIo io = {&se, FakeRead, FakeWrite};
    UINT32 config = 0u;

    /* prepare must accept the fake: proto = I2C, clock enabled, SCL counters set. */
    CHECK(qcom_geni_i2c_prepare(&geni, &io, 0x40u, &config) == 0);
    CHECK(((config >> 24) & 0xFFu) == QCOM_GENI_PROTO_I2C);
    CHECK((config & 0xFFu) == 1u);

    /* (a) 4-byte big-endian register address write (STOP held) + 4-byte read. */
    FakeSetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC, 0x00000008u);
    UINT8 command[4];
    UINT8 data[4] = {0xEEu, 0xEEu, 0xEEu, 0xEEu};
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    CHECK(qcom_geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)QcomGeniI2cDone);
    CHECK(se.cmdCount == 4u);
    CHECK(se.cmd[0] == 0x00u && se.cmd[1] == 0x00u && se.cmd[2] == 0x4Cu && se.cmd[3] == 0x00u);
    CHECK(se.addressSeen == 0x40u); /* the amplifier's 7-bit address went into M_CMD0 */
    CHECK(se.holdSeen);             /* the address write held the stop condition */
    CHECK(dagu_cs35l41_be32_decode(data) == 0x00000008u);

    /* (b) DEVID reads back as the 4-byte big-endian value the decoder expects. */
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DEVID);
    CHECK(qcom_geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)QcomGeniI2cDone);
    CHECK(dagu_cs35l41_be32_decode(data) == DAGU_CS35L41_DEVID_EXPECTED);
    CHECK(dagu_cs35l41_devid_valid(dagu_cs35l41_be32_decode(data)));

    /* (c) 4+4 byte register write: address then value, no stop hold on the write command. */
    UINT8 writeFrame[8];
    dagu_cs35l41_be32_encode(writeFrame, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    dagu_cs35l41_be32_encode(writeFrame + 4, 0xA5A5u);
    CHECK(qcom_geni_i2c_start_write_buffer(&geni, writeFrame, 8u) == 0);
    CHECK(Pump(&geni) == (UINT32)QcomGeniI2cDone);
    CHECK(se.writes == 1u);
    CHECK(!se.holdSeen);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC) == 0xA5A5u);
    CHECK(se.cmdCount == 8u);
    CHECK(se.cmd[0] == 0x00u && se.cmd[1] == 0x00u && se.cmd[2] == 0x4Cu && se.cmd[3] == 0x00u);
    CHECK(se.cmd[4] == 0x00u && se.cmd[5] == 0x00u && se.cmd[6] == 0xA5u && se.cmd[7] == 0xA5u);

    /* The bus stays usable for the next amplifier's read. */
    CHECK(qcom_geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)QcomGeniI2cDone);
    CHECK(dagu_cs35l41_be32_decode(data) == DAGU_CS35L41_DEVID_EXPECTED);

    /* (d) the documented boundary: 1..8 command bytes, so 9 is rejected, not truncated. */
    UINT8 nine[9] = {};
    CHECK(qcom_geni_i2c_start_read_buffer(&geni, nine, 9u, data, 4u) == -1);
    CHECK(!qcom_geni_i2c_busy(&geni));
}

/* ---- 5b. the same four shapes through QcomGeniI2cBus, the layer the probe calls ------------
 *
 * DaguAudioAmpProbe.cpp no longer touches the state machine: readRegister() is one
 * qcom_i2c_write_read(4 + 4) and writeRegister() is one qcom_i2c_write_raw(8). This section pins
 * exactly those two calls -- including the point of the shared layer, that the slave address
 * travels with the transaction instead of being written into the engine from the outside. */
static void TestBusProbePath()
{
    FakeSe se = {};
    QcomGeniI2cBus bus;
    const QcomGeniIo io = {&se, FakeRead, FakeWrite};
    QcomGeniI2cBusConfig cfg = QCOM_I2C_BUS_CONFIG_INIT;
    cfg.address = 0x40u;
    cfg.timeoutUs = 4000u;
    cfg.udelay = nullptr; /* poll without waiting: the fake answers on the first status read */

    CHECK(qcom_i2c_bus_init(&bus, &io, &cfg) == QCOM_I2C_OK);
    CHECK(qcomI2cBusReady(&bus));
    CHECK(((bus.protoClock >> 24) & 0xFFu) == QCOM_GENI_PROTO_I2C);
    CHECK((bus.protoClock & 0xFFu) == 1u);

    /* (a) the probe's read: 4-byte big-endian register address (stop held) + 4 bytes back. */
    FakeSetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC, 0x00000008u);
    UINT8 command[4];
    UINT8 data[4] = {0xEEu, 0xEEu, 0xEEu, 0xEEu};
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    CHECK(qcom_i2c_write_read(&bus, 0x40u, command, 4u, data, 4u) == QCOM_I2C_OK);
    CHECK(se.cmdCount == 4u);
    CHECK(se.cmd[0] == 0x00u && se.cmd[1] == 0x00u && se.cmd[2] == 0x4Cu && se.cmd[3] == 0x00u);
    CHECK(se.addressSeen == 0x40u); /* the amplifier's 7-bit address went into M_CMD0 */
    CHECK(se.holdSeen);             /* the address phase held the stop condition */
    CHECK(dagu_cs35l41_be32_decode(data) == 0x00000008u);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == 0); /* the bus hands the engine back idle */

    /* (b) the probe's write: 8-byte big-endian {register, value}, no stop hold. */
    UINT8 frame[8];
    dagu_cs35l41_be32_encode(frame, DAGU_CS35L41_REG_PWR_CTRL1);
    dagu_cs35l41_be32_encode(frame + 4, DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);
    CHECK(qcom_i2c_write_raw(&bus, 0x42u, frame, 8u) == QCOM_I2C_OK);
    CHECK(se.addressSeen == 0x42u); /* the address is per transaction, not engine state */
    CHECK(!se.holdSeen);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL1) == DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);

    /* (c) a 9-byte command phase is refused, not truncated, and nothing is left running. */
    UINT8 nine[9] = {};
    CHECK(qcom_i2c_write_read(&bus, 0x40u, nine, 9u, data, 4u) == QCOM_I2C_ERR_PARAM);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == 0);

    /* (d) two amplifiers on one engine, back to back: each transfer carries its own address. */
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DEVID);
    CHECK(qcom_i2c_write_read(&bus, 0x43u, command, 4u, data, 4u) == QCOM_I2C_OK);
    CHECK(se.addressSeen == 0x43u);
    CHECK(dagu_cs35l41_devid_valid(dagu_cs35l41_be32_decode(data)));
    CHECK(qcom_geni_i2c_busy(&bus.eng) == 0);
}

/* ---- 6. Tertiary TDM: the exact 6.144 MHz encodings, read from the vendor driver ---- */
static void TestTdmEncodings()
{
    /* cs35l41_pll_sysclk[]: 6144000 -> 0x28 (3072000 -> 0x21, 1536000 -> 0x1B). */
    CHECK(dagu_cs35l41_sp_rate_code(DAGU_CS35L41_BCLK_6144K) == 0x28u);
    CHECK(dagu_cs35l41_sp_rate_code(DAGU_CS35L41_BCLK_3072K) == 0x21u);
    CHECK(dagu_cs35l41_sp_rate_code(DAGU_CS35L41_BCLK_1536K) == 0x1Bu);
    /* An unknown rate is not allowed to tune the PLL to nothing: it falls back to the board. */
    CHECK(dagu_cs35l41_sp_rate_code(0u) == 0x28u);
    CHECK(dagu_cs35l41_sp_rate_code(44100u) == 0x28u);

    /* PLL_CLK_CTRL: REFCLK_FREQ 0x28 << 5 = 0x500, CLK_SEL = 0 (BCLK), CLK_EN = bit 4,
     * FORCE_EN = bit 16 -> 0x00010510. 3072k -> 0x10430, 1536k -> 0x10370. */
    CHECK(dagu_cs35l41_pll_clk_ctrl(DAGU_CS35L41_BCLK_6144K) == 0x00010510u);
    CHECK(dagu_cs35l41_pll_clk_ctrl(DAGU_CS35L41_BCLK_3072K) == 0x00010430u);
    CHECK(dagu_cs35l41_pll_clk_ctrl(DAGU_CS35L41_BCLK_1536K) == 0x00010370u);
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & DAGU_CS35L41_PLL_REFCLK_FREQ_MASK) == 0x500u);
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & DAGU_CS35L41_PLL_CLK_SEL_MASK) == 0u);
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & DAGU_CS35L41_PLL_CLK_EN) != 0u);
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & DAGU_CS35L41_PLL_FORCE_EN) != 0u);
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & DAGU_CS35L41_PLL_OPENLOOP) == 0u);
    /* The composed value never sets a bit outside the five PLL fields it owns. */
    CHECK((dagu_cs35l41_pll_clk_ctrl(6144000u) & ~DAGU_CS35L41_PLL_CLK_CTRL_MASK) == 0u);

    /* SP_FORMAT: DSP_A (ASP_FMT 0), 32-bit RX/TX slot width, slave, FSYNC polarity in bit 2. */
    CHECK(dagu_cs35l41_sp_format(true) == 0x20200004u);
    CHECK(dagu_cs35l41_sp_format(false) == 0x20200000u);
    CHECK((dagu_cs35l41_sp_format(true) & DAGU_CS35L41_SP_FORMAT_ASP_FMT_MASK) == 0u);
    CHECK((dagu_cs35l41_sp_format(true) & DAGU_CS35L41_SP_FORMAT_SCLK_MSTR) == 0u);
    CHECK((dagu_cs35l41_sp_format(true) & DAGU_CS35L41_SP_FORMAT_LRCLK_MSTR) == 0u);
    CHECK((dagu_cs35l41_sp_format(true) & DAGU_CS35L41_SP_FORMAT_LRCLK_INV) != 0u);
    CHECK((dagu_cs35l41_sp_format(false) & DAGU_CS35L41_SP_FORMAT_LRCLK_INV) == 0u);
    CHECK((dagu_cs35l41_sp_format(true) & DAGU_CS35L41_SP_FORMAT_SCLK_INV) == 0u);
    CHECK(((dagu_cs35l41_sp_format(true) >> 24) & 0xFFu) == 0x20u);
    CHECK(((dagu_cs35l41_sp_format(true) >> 16) & 0xFFu) == 0x20u);
    /* 32-bit slots, but the sample width is the 16-bit SP_RX_WL, not SP_FORMAT. */
    CHECK(DAGU_CS35L41_SP_RX_WL_16 == 16u);
    CHECK(DAGU_CS35L41_TDM_SLOT_BITS == 32u);
    CHECK(DAGU_CS35L41_TDM_SLOTS * DAGU_CS35L41_TDM_SLOT_BITS * DAGU_CS35L41_TDM_RATE_HZ ==
          DAGU_CS35L41_BCLK_6144K);

    /* AMP_DIG_VOL_CTRL: 11-bit two's complement, 0.125 dB/LSB, 4 ms ramp in bits 2:0.
     * -18 dB -> -144 -> 0x770 -> 0x3B80 | 0x4 = 0x3B84. */
    CHECK(dagu_cs35l41_vol_reg_from_db(0) == 0x00000004u);
    CHECK(dagu_cs35l41_vol_reg_from_db(-18) == 0x00003B84u);
    CHECK(dagu_cs35l41_vol_reg_from_db(-18) == ((0x770u << 3) | 0x4u));
    CHECK(dagu_cs35l41_vol_reg_from_db(-1) == ((((UINT32)(-8 + 2048) & 0x7FFu) << 3) | 0x4u));
    CHECK(dagu_cs35l41_vol_reg_from_db(-6) == ((0x7D0u << 3) | 0x4u));
    CHECK(dagu_cs35l41_vol_reg_from_db(-60) == ((0x620u << 3) | 0x4u));
    CHECK(dagu_cs35l41_vol_reg_from_db(-102) == ((0x620u << 3) | 0x4u)); /* clamped to -60 */
    /* Never boost: a positive or absurd gain clamps to 0 dB, i.e. field 0x000. */
    CHECK(dagu_cs35l41_vol_reg_from_db(6) == 0x00000004u);
    CHECK(dagu_cs35l41_vol_reg_from_db(96) == 0x00000004u);
    CHECK(dagu_cs35l41_vol_reg_from_db(0) == 0x00000004u);
    CHECK(dagu_cs35l41_vol_reg_from_db(-100000) == ((0x620u << 3) | 0x4u));
    /* Fields stay inside the documented mask: bits 13:3 only, ramp in bits 2:0. */
    for (INT32 db = -60; db <= 0; db += 3) {
        const UINT32 reg = dagu_cs35l41_vol_reg_from_db(db);
        CHECK((reg & ~DAGU_CS35L41_AMP_DIG_VOL_MASK) == 0u);
        CHECK((reg & DAGU_CS35L41_AMP_DIG_VOL_RAMP_4MS) == DAGU_CS35L41_AMP_DIG_VOL_RAMP_4MS);
    }

    /* Mute code: one step below -102 dB, 30 ms ramp (0x4CF << 3 | 7 = 0x267F). */
    CHECK(dagu_cs35l41_vol_reg_mute() == 0x0000267Fu);
    CHECK(dagu_cs35l41_vol_reg_mute() != dagu_cs35l41_vol_reg_from_db(0));
}

/* ---- 7. Tertiary TDM programs: order, slot clamp, capacity bound ---- */
static void TestTdmPrograms()
{
    DaguCs35l41TdmConfig cfg;
    cfg.rx_slot = 2u;
    cfg.gain_db = -18;
    cfg.invert_fsync = true;
    cfg.bclk_hz = DAGU_CS35L41_BCLK_6144K;

    DaguCs35l41Step init[DAGU_CS35L41_MAX_STEPS];
    const UINT32 count = dagu_cs35l41_build_tdm_init(&cfg, init, DAGU_CS35L41_MAX_STEPS);
    CHECK(count > 0u && count <= DAGU_CS35L41_MAX_STEPS);

    /* Identity first, like the Phase A program. */
    CHECK(init[0].op == DAGU_CS35L41_OP_READ && init[0].reg == DAGU_CS35L41_REG_DEVID);
    CHECK(init[1].op == DAGU_CS35L41_OP_READ && init[1].reg == DAGU_CS35L41_REG_REVID);

    /* The analog output is muted before anything is reprogrammed, and unmuted last. */
    CHECK(init[2].op == DAGU_CS35L41_OP_UPDATE &&
          init[2].reg == DAGU_CS35L41_REG_AMP_OUT_MUTE &&
          init[2].value == DAGU_CS35L41_AMP_OUT_MUTE_EN);
    CHECK(init[count - 1u].op == DAGU_CS35L41_OP_UPDATE &&
          init[count - 1u].reg == DAGU_CS35L41_REG_AMP_OUT_MUTE &&
          init[count - 1u].value == 0u);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_AMP_OUT_MUTE,
                  DAGU_CS35L41_AMP_OUT_MUTE_EN) == 2u);

    /* 6.144 MHz PLL: the field updates end at 0x00000510 under mask 0x000107F7. The stock
     * k81 component_set_sysclk() leaves FORCE_EN (bit 16) clear, so init must not write it. */
    const UINT32 pllRef = IndexOf(init, count, DAGU_CS35L41_OP_UPDATE,
                                 DAGU_CS35L41_REG_PLL_CLK_CTRL, 0x28u << 5);
    CHECK(pllRef != 0xFFFFFFFFu);
    CHECK(init[pllRef].mask == DAGU_CS35L41_PLL_REFCLK_FREQ_MASK);
    const UINT32 pllEn = IndexOf(init, count, DAGU_CS35L41_OP_UPDATE,
                                 DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_CLK_EN);
    CHECK(pllEn != 0xFFFFFFFFu);
    const UINT32 pllForce = IndexOf(init, count, DAGU_CS35L41_OP_UPDATE,
                                    DAGU_CS35L41_REG_PLL_CLK_CTRL, DAGU_CS35L41_PLL_FORCE_EN);
    CHECK(pllForce == 0xFFFFFFFFu);

    /* SP_FORMAT / SP_RATE_CTRL / GLOBAL_CLK_CTRL / SP_RX_WL / SP_TX_WL. */
    const UINT32 format = IndexOf(init, count, DAGU_CS35L41_OP_UPDATE,
                                  DAGU_CS35L41_REG_SP_FORMAT, 0x20200004u);
    CHECK(format != 0xFFFFFFFFu);
    CHECK(init[format].mask == DAGU_CS35L41_SP_FORMAT_TDM_MASK);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_RATE_CTRL,
                  0x28u) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_GLOBAL_CLK_CTRL,
                  DAGU_CS35L41_GLOBAL_CLK_48K) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_RX_WL,
                  DAGU_CS35L41_SP_RX_WL_16) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_TX_WL,
                  DAGU_CS35L41_SP_RX_WL_16) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_HIZ_CTRL,
                  DAGU_CS35L41_ASP_SDOUT_HIZ) != 0xFFFFFFFFu);

    /* Boost 4000 mA / 1000 nH / 15 uF, internal boost, DAC source, slot, volume. */
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_BSTCVRT_PEAK_CUR,
                  0x40u) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_BSTCVRT_COEFF,
                  0x2424u) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_BSTCVRT_SLOPE_LBST,
                  0x7500u) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_PWR_CTRL2,
                  DAGU_CS35L41_PWR_CTRL2_BST_EN_INT) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_DAC_PCM1_SRC,
                  0x08u) != 0xFFFFFFFFu);
    const UINT32 slot = IndexOf(init, count, DAGU_CS35L41_OP_UPDATE,
                                DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, 2u);
    CHECK(slot != 0xFFFFFFFFu);
    CHECK(init[slot].mask == DAGU_CS35L41_SP_FRAME_RX_SLOT_MASK);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL,
                  0x00003B84u) != 0xFFFFFFFFu);
    CHECK(IndexOf(init, count, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_AMP_GAIN_CTRL,
                  0u) == 0xFFFFFFFFu); /* analog gain is left as OTP set it */

    /* Slots 0..3 pass through, anything above 3 clamps to the last of the four slots. */
    for (UINT32 want = 0; want <= 3u; ++want) {
        DaguCs35l41TdmConfig probe = cfg;
        probe.rx_slot = (UINT8)want;
        DaguCs35l41Step steps[DAGU_CS35L41_MAX_STEPS];
        const UINT32 n = dagu_cs35l41_build_tdm_init(&probe, steps, DAGU_CS35L41_MAX_STEPS);
        CHECK(IndexOf(steps, n, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT,
                      want) != 0xFFFFFFFFu);
    }
    DaguCs35l41TdmConfig high = cfg;
    high.rx_slot = 9u;
    DaguCs35l41Step highSteps[DAGU_CS35L41_MAX_STEPS];
    const UINT32 highCount = dagu_cs35l41_build_tdm_init(&high, highSteps,
                                                        DAGU_CS35L41_MAX_STEPS);
    CHECK(IndexOf(highSteps, highCount, DAGU_CS35L41_OP_UPDATE,
                  DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, 3u) != 0xFFFFFFFFu);

    /* FSYNC polarity is the only difference between the two AB-test variants. */
    DaguCs35l41TdmConfig normal = cfg;
    normal.invert_fsync = false;
    DaguCs35l41Step normalSteps[DAGU_CS35L41_MAX_STEPS];
    const UINT32 normalCount = dagu_cs35l41_build_tdm_init(&normal, normalSteps,
                                                          DAGU_CS35L41_MAX_STEPS);
    CHECK(IndexOf(normalSteps, normalCount, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_FORMAT,
                  0x20200000u) != 0xFFFFFFFFu);
    CHECK(normalCount == count);

    /* 3.072 MHz only moves the PLL / rate code. */
    DaguCs35l41TdmConfig half = cfg;
    half.bclk_hz = DAGU_CS35L41_BCLK_3072K;
    DaguCs35l41Step halfSteps[DAGU_CS35L41_MAX_STEPS];
    const UINT32 halfCount = dagu_cs35l41_build_tdm_init(&half, halfSteps,
                                                        DAGU_CS35L41_MAX_STEPS);
    CHECK(IndexOf(halfSteps, halfCount, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_PLL_CLK_CTRL,
                  0x21u << 5) != 0xFFFFFFFFu);
    CHECK(IndexOf(halfSteps, halfCount, DAGU_CS35L41_OP_UPDATE, DAGU_CS35L41_REG_SP_RATE_CTRL,
                  0x21u) != 0xFFFFFFFFu);

    /* Defaults: a NULL config is the board (slot 0, -18 dB, FSYNC inverted, 6.144 MHz). */
    DaguCs35l41Step defaults[DAGU_CS35L41_MAX_STEPS];
    const UINT32 defaultCount = dagu_cs35l41_build_tdm_init(nullptr, defaults,
                                                           DAGU_CS35L41_MAX_STEPS);
    CHECK(defaultCount == count);
    CHECK(IndexOf(defaults, defaultCount, DAGU_CS35L41_OP_UPDATE,
                  DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL, 0x00003B84u) != 0xFFFFFFFFu);
    CHECK(IndexOf(defaults, defaultCount, DAGU_CS35L41_OP_UPDATE,
                  DAGU_CS35L41_REG_SP_FORMAT, 0x20200004u) != 0xFFFFFFFFu);
    CHECK(IndexOf(defaults, defaultCount, DAGU_CS35L41_OP_UPDATE,
                  DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, 0u) != 0xFFFFFFFFu);

    /* Capacity is a hard bound here too, and a NULL buffer writes nothing. */
    DaguCs35l41Step small[4] = {};
    CHECK(dagu_cs35l41_build_tdm_init(&cfg, small, 4u) == 4u);
    for (UINT32 i = 0; i < 4u; ++i) {
        CHECK(small[i].op == init[i].op && small[i].reg == init[i].reg &&
              small[i].value == init[i].value);
    }
    CHECK(dagu_cs35l41_build_tdm_init(&cfg, small, 0u) == 0u);
    CHECK(dagu_cs35l41_build_tdm_init(&cfg, nullptr, 8u) == 0u);

    /* Power-up: ASP RX1 first, patch, AMP_EN, GLOBAL_EN, delay, PUP_DONE handshake. */
    DaguCs35l41Step up[DAGU_CS35L41_MAX_STEPS];
    const UINT32 upCount = dagu_cs35l41_build_power_up(&cfg, up, DAGU_CS35L41_MAX_STEPS);
    CHECK(upCount > 0u && upCount <= DAGU_CS35L41_MAX_STEPS);
    const UINT32 rx1 = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE,
                               DAGU_CS35L41_REG_SP_ENABLES, DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN);
    const UINT32 patchUp = IndexOf(up, upCount, DAGU_CS35L41_OP_WRITE,
                                   DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PUP_PATCH);
    const UINT32 ampEn = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE,
                                 DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_AMP_EN);
    const UINT32 globalEn = IndexOf(up, upCount, DAGU_CS35L41_OP_UPDATE,
                                    DAGU_CS35L41_REG_PWR_CTRL1,
                                    DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);
    CHECK(rx1 == 0u);
    CHECK(rx1 < patchUp && patchUp < ampEn && ampEn < globalEn);
    CHECK(up[1].value == DAGU_CS35L41_TEST_KEY_1 && up[5].value == DAGU_CS35L41_TEST_KEY_4);
    CHECK(up[upCount - 1u].op == DAGU_CS35L41_OP_WRITE &&
          up[upCount - 1u].reg == DAGU_CS35L41_REG_IRQ1_STATUS1 &&
          up[upCount - 1u].value == DAGU_CS35L41_IRQ1_PUP_DONE);
    CHECK(IndexOf(up, upCount, DAGU_CS35L41_OP_DELAY_MS, 0u, 5u) > globalEn);

    /* Power-down: mute, fade, GLOBAL_EN off, AMP_EN off, pdn patch, ASP RX1 off. */
    DaguCs35l41Step down[DAGU_CS35L41_MAX_STEPS];
    const UINT32 downCount = dagu_cs35l41_build_power_down(&cfg, down, DAGU_CS35L41_MAX_STEPS);
    CHECK(downCount > 0u && downCount <= DAGU_CS35L41_MAX_STEPS);
    CHECK(down[0].op == DAGU_CS35L41_OP_UPDATE &&
          down[0].reg == DAGU_CS35L41_REG_AMP_OUT_MUTE && down[0].value == 1u);
    CHECK(down[1].reg == DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL &&
          down[1].value == dagu_cs35l41_vol_reg_mute());
    const UINT32 globalOff = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                     DAGU_CS35L41_REG_PWR_CTRL1, 0u);
    const UINT32 ampOff = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                  DAGU_CS35L41_REG_PWR_CTRL2, 0u);
    const UINT32 patchDown = IndexOf(down, downCount, DAGU_CS35L41_OP_WRITE,
                                     DAGU_CS35L41_REG_PUP_PATCH_REG, DAGU_CS35L41_PDN_PATCH);
    const UINT32 rx1Off = IndexOf(down, downCount, DAGU_CS35L41_OP_UPDATE,
                                  DAGU_CS35L41_REG_SP_ENABLES, 0u);
    CHECK(globalOff < ampOff && ampOff < patchDown && patchDown < rx1Off);
    CHECK(down[downCount - 1u].reg == DAGU_CS35L41_REG_SP_ENABLES);
}

/* ---- 8. the TDM programs over the real QcomGeniI2c state machine ---- */

namespace {

/* Walks a program exactly as DaguAudioAmpProbe.cpp does: WRITE and UPDATE are 8-byte
 * big-endian frames, UPDATE reads first (except the write-1-to-clear status register), READ is
 * a 4+4 byte transfer and DELAY_MS is skipped so the test stays instant. */
BOOL ExecProgram(FakeSe *se, QcomGeniI2c *geni, UINT8 address, const DaguCs35l41Step *steps,
                 UINT32 count, UINT32 *lastIrq1)
{
    const QcomGeniIo io = {se, FakeRead, FakeWrite};
    geni->io = io;
    for (UINT32 i = 0; i < count; ++i) {
        const DaguCs35l41Step &step = steps[i];
        UINT8 frame[8];
        switch (step.op) {
        case DAGU_CS35L41_OP_WRITE: {
            dagu_cs35l41_be32_encode(frame, step.reg);
            dagu_cs35l41_be32_encode(frame + 4, step.value);
            if (qcom_geni_i2c_start_write_buffer(geni, frame, 8u) != 0) return false;
            if (Pump(geni) != (UINT32)QcomGeniI2cDone) return false;
            break;
        }
        case DAGU_CS35L41_OP_READ: {
            UINT8 command[4];
            UINT8 data[4] = {};
            dagu_cs35l41_be32_encode(command, step.reg);
            geni->address = address;
            if (qcom_geni_i2c_start_read_buffer(geni, command, 4u, data, 4u) != 0) return false;
            if (Pump(geni) != (UINT32)QcomGeniI2cDone) return false;
            if (step.reg == DAGU_CS35L41_REG_IRQ1_STATUS1) {
                *lastIrq1 = dagu_cs35l41_be32_decode(data);
            }
            break;
        }
        case DAGU_CS35L41_OP_UPDATE: {
            UINT32 value = 0u;
            if (step.reg != DAGU_CS35L41_REG_IRQ1_STATUS1) {
                UINT8 command[4];
                UINT8 data[4] = {};
                dagu_cs35l41_be32_encode(command, step.reg);
                geni->address = address;
                if (qcom_geni_i2c_start_read_buffer(geni, command, 4u, data, 4u) != 0) return false;
                if (Pump(geni) != (UINT32)QcomGeniI2cDone) return false;
                value = dagu_cs35l41_be32_decode(data);
            }
            dagu_cs35l41_be32_encode(frame, step.reg);
            dagu_cs35l41_be32_encode(frame + 4, (value & ~step.mask) | (step.value & step.mask));
            if (qcom_geni_i2c_start_write_buffer(geni, frame, 8u) != 0) return false;
            if (Pump(geni) != (UINT32)QcomGeniI2cDone) return false;
            break;
        }
        case DAGU_CS35L41_OP_DELAY_MS:
            break;
        default:
            return false;
        }
    }
    return true;
}

}  // namespace

static void TestTdmSequenceOnGeni()
{
    FakeSe se = {};
    QcomGeniI2c geni;
    const QcomGeniIo io = {&se, FakeRead, FakeWrite};
    UINT32 config = 0u;
    CHECK(qcom_geni_i2c_prepare(&geni, &io, 0x40u, &config) == 0);

    DaguCs35l41TdmConfig cfg;
    cfg.rx_slot = 3u;
    cfg.gain_db = -18;
    cfg.invert_fsync = true;
    cfg.bclk_hz = DAGU_CS35L41_BCLK_6144K;

    DaguCs35l41Step steps[DAGU_CS35L41_MAX_STEPS];
    UINT32 lastIrq1 = 0u;

    /* init: the chip must end muted-then-unmuted with the TDM plumbing in place. */
    UINT32 count = dagu_cs35l41_build_tdm_init(&cfg, steps, DAGU_CS35L41_MAX_STEPS);
    CHECK(ExecProgram(&se, &geni, 0x40u, steps, count, &lastIrq1));
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_AMP_OUT_MUTE) == 0u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_FORMAT) == 0x20200004u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_RATE_CTRL) == 0x28u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_RX_WL) == 16u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_TX_WL) == 16u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT) == 3u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PLL_CLK_CTRL) == 0x00000510u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_GLOBAL_CLK_CTRL) == DAGU_CS35L41_GLOBAL_CLK_48K);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC) == 0x08u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL) == 0x00003B84u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_BSTCVRT_PEAK_CUR) == 0x40u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_BSTCVRT_COEFF) == 0x2424u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_BSTCVRT_SLOPE_LBST) == 0x7500u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_HIZ_CTRL) == 3u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL1) == 0u); /* GLOBAL_EN is the pup's job */

    /* power_up: ASP RX1 enabled, patch written, AMP_EN and GLOBAL_EN set. */
    count = dagu_cs35l41_build_power_up(&cfg, steps, DAGU_CS35L41_MAX_STEPS);
    CHECK(ExecProgram(&se, &geni, 0x40u, steps, count, &lastIrq1));
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_ENABLES) == DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PUP_PATCH_REG) == DAGU_CS35L41_PUP_PATCH);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL2) ==
          (DAGU_CS35L41_PWR_CTRL2_BST_EN_INT | DAGU_CS35L41_PWR_CTRL2_AMP_EN));
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL1) == DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN);

    /* power_down: muted, faded, GLOBAL_EN clear, pdn patch in, ASP RX1 off. */
    count = dagu_cs35l41_build_power_down(&cfg, steps, DAGU_CS35L41_MAX_STEPS);
    CHECK(ExecProgram(&se, &geni, 0x40u, steps, count, &lastIrq1));
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_AMP_OUT_MUTE) == 1u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL) == dagu_cs35l41_vol_reg_mute());
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL1) == 0u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PWR_CTRL2) == DAGU_CS35L41_PWR_CTRL2_BST_EN_INT);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_PUP_PATCH_REG) == DAGU_CS35L41_PDN_PATCH);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_ENABLES) == 0u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_FORMAT) == 0x20200004u); /* left configured */

    /* The FSYNC AB variant rewrites only bit 2 of SP_FORMAT. */
    cfg.invert_fsync = false;
    count = dagu_cs35l41_build_tdm_init(&cfg, steps, DAGU_CS35L41_MAX_STEPS);
    CHECK(ExecProgram(&se, &geni, 0x40u, steps, count, &lastIrq1));
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_FORMAT) == 0x20200000u);

    /* A second amp on the other address of the same bus sees its own slot only. */
    cfg.invert_fsync = true;
    cfg.rx_slot = 1u;
    cfg.gain_db = 0;
    count = dagu_cs35l41_build_tdm_init(&cfg, steps, DAGU_CS35L41_MAX_STEPS);
    CHECK(ExecProgram(&se, &geni, 0x41u, steps, count, &lastIrq1));
    CHECK(se.addressSeen == 0x41u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT) == 1u);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL) == 0x00000004u);
}

int main()
{
    TestBe32();
    TestDevid();
    TestInitProgram();
    TestPowerPrograms();
    TestGeni4ByteFrames();
    TestBusProbePath();
    TestTdmEncodings();
    TestTdmPrograms();
    TestTdmSequenceOnGeni();
    std::printf("audio_amp_test: %u passed, %u failed\n", gPass, gFail);
    return gFail ? 1 : 0;
}
