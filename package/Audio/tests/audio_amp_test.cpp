/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu CS35L41 amplifier path (package/Audio/amp).
 *
 * Two halves, both device-free:
 *   1. DaguCs35l41Core: the 32-bit big-endian codec, the DEVID mask, the 4000 mA boost
 *      field, the ASP direct-to-DAC route and the power-up/down patch order. A wrong value
 *      here is a speaker that pops, a boost that trips, or an amplifier that never enables.
 *   2. GeniI2c (the real package/Backlight/GeniI2c.c, linked in as C) against a fake serial
 *      engine: this pins the exact frame the probe issues -- a 4-byte big-endian register
 *      address write holding the stop condition, then a 4-byte read, and the 4+4 byte write
 *      form -- including the address/STOP_STRETCH bits of M_CMD0 and the FIFO word packing.
 *      The fake raises the same M_IRQ bits the hardware does, so the state machine (not a
 *      hand-written shortcut) is what is being checked.
 *
 * Build/run (from the device repository root):
 *   clang -std=c11 -Wall -Wextra -Werror -I package/common \
 *       -c package/Backlight/GeniI2c.c -o /tmp/geni.o
 *   clang -std=c11 -Wall -Wextra -Werror -I package/common -I package/Audio/amp \
 *       -c package/Audio/amp/DaguCs35l41Core.c -o /tmp/core.o
 *   clang++ -std=c++17 -Wall -Wextra -Werror -I package/common -I package/Audio/amp \
 *       -I package/Backlight package/Audio/tests/audio_amp_test.cpp /tmp/geni.o /tmp/core.o \
 *       -o /tmp/audio_amp_test && /tmp/audio_amp_test
 */
#include <cstdio>

#include "types.h"
#include "DaguCs35l41Core.h"
#include "GeniI2c.h"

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

/* ---- 5. the real GeniI2c state machine against a fake serial engine ---- */

namespace {

/* The fake GENI window is 16 KiB; CS35L41 registers live far above it, so the few that the
 * probe uses are kept in a tiny (register, value) table instead. */
struct AmpRegister {
    UINT32 reg;
    UINT32 value;
};

struct FakeSe {
    UINT32 regs[0x1000u / 4u];
    AmpRegister ampRegs[8];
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
    case GENI_FW_REVISION:
        return (UINT32)GENI_PROTO_I2C << 8;
    case GENI_IF_DISABLE:
        return 0u;
    case GENI_CLK_CFG:
        return 1u;
    case GENI_SCL_COUNTERS:
        return 0x00123456u;
    case GENI_HW_PARAM_0:
    case GENI_HW_PARAM_1:
        return 16u << 16;
    case GENI_M_IRQ_STATUS:
        return se->irq;
    case GENI_TX_FIFO_STATUS:
        return 0u;
    case GENI_RX_FIFO_STATUS:
        return se->rxAvailWords;
    case GENI_RX_FIFO: {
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
    case GENI_M_IRQ_CLEAR:
        se->irq &= ~value;
        return;
    case GENI_TX_LEN:
        se->txLen = value;
        return;
    case GENI_RX_LEN:
        se->rxLen = value;
        return;
    case GENI_M_CMD0:
        se->cmdOp = (value >> 27) & 0x7u;
        se->addressSeen = (value >> 9) & 0xFFu;
        if (se->cmdOp == GENI_OP_WRITE) {
            se->holdSeen = (value & GENI_STOP_STRETCH) != 0u;
            se->txNeedWords = (se->txLen + 3u) / 4u;
            se->txGotWords = 0u;
            se->cmdCount = 0u;
            se->irq |= GENI_M_TX_WATERMARK;
        } else if (se->cmdOp == GENI_OP_READ) {
            const UINT32 reg32 = dagu_cs35l41_be32_decode(se->cmd);
            const UINT32 v = FakeGetAmp(se, reg32);
            se->rxBytes[0] = (UINT8)(v >> 24);
            se->rxBytes[1] = (UINT8)(v >> 16);
            se->rxBytes[2] = (UINT8)(v >> 8);
            se->rxBytes[3] = (UINT8)v;
            se->rxByteCount = se->rxLen ? se->rxLen : 4u;
            se->rxAvailWords = (se->rxByteCount + 3u) / 4u;
            se->rxPopped = 0u;
            se->irq |= GENI_M_CMD_DONE;
        }
        return;
    case GENI_TX_FIFO:
        for (UINT32 k = 0; k < 4u; ++k) {
            if (se->cmdCount < sizeof se->cmd) {
                se->cmd[se->cmdCount++] = (UINT8)(value >> (8u * k));
            }
        }
        ++se->txGotWords;
        se->irq |= GENI_M_TX_WATERMARK;
        if (se->txGotWords >= se->txNeedWords) {
            se->irq |= GENI_M_CMD_DONE;
            /* A 4+4 byte write is a register write; a 4-byte one is a read's command. */
            if (se->cmdOp == GENI_OP_WRITE && se->txLen == 8u) {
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

UINT32 Pump(GeniI2c *geni)
{
    for (UINT32 step = 0; step < 2000u; ++step) {
        if (!geni_i2c_busy(geni)) return GeniDone;
        const INT32 result = geni_i2c_poll(geni);
        if (result == GeniDone) return (UINT32)GeniDone;
        if (result == GeniFailed) return (UINT32)GeniFailed;
    }
    return (UINT32)GeniErrTimeout;
}

}  // namespace

static void TestGeni4ByteFrames()
{
    FakeSe se = {};
    GeniI2c geni;
    const GeniIo io = {FakeRead, FakeWrite, &se};
    UINT32 config = 0u;

    /* prepare must accept the fake: proto = I2C, clock enabled, SCL counters set. */
    CHECK(geni_i2c_prepare(&geni, &io, 0x40u, &config) == 0);
    CHECK(((config >> 24) & 0xFFu) == GENI_PROTO_I2C);
    CHECK((config & 0xFFu) == 1u);

    /* (a) 4-byte big-endian register address write (STOP held) + 4-byte read. */
    FakeSetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC, 0x00000008u);
    UINT8 command[4];
    UINT8 data[4] = {0xEEu, 0xEEu, 0xEEu, 0xEEu};
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    CHECK(geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)GeniDone);
    CHECK(se.cmdCount == 4u);
    CHECK(se.cmd[0] == 0x00u && se.cmd[1] == 0x00u && se.cmd[2] == 0x4Cu && se.cmd[3] == 0x00u);
    CHECK(se.addressSeen == 0x40u); /* the amplifier's 7-bit address went into M_CMD0 */
    CHECK(se.holdSeen);             /* the address write held the stop condition */
    CHECK(dagu_cs35l41_be32_decode(data) == 0x00000008u);

    /* (b) DEVID reads back as the 4-byte big-endian value the decoder expects. */
    dagu_cs35l41_be32_encode(command, DAGU_CS35L41_REG_DEVID);
    CHECK(geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)GeniDone);
    CHECK(dagu_cs35l41_be32_decode(data) == DAGU_CS35L41_DEVID_EXPECTED);
    CHECK(dagu_cs35l41_devid_valid(dagu_cs35l41_be32_decode(data)));

    /* (c) 4+4 byte register write: address then value, no stop hold on the write command. */
    UINT8 writeFrame[8];
    dagu_cs35l41_be32_encode(writeFrame, DAGU_CS35L41_REG_DAC_PCM1_SRC);
    dagu_cs35l41_be32_encode(writeFrame + 4, 0xA5A5u);
    CHECK(geni_i2c_start_write_buffer(&geni, writeFrame, 8u) == 0);
    CHECK(Pump(&geni) == (UINT32)GeniDone);
    CHECK(se.writes == 1u);
    CHECK(!se.holdSeen);
    CHECK(FakeGetAmp(&se, DAGU_CS35L41_REG_DAC_PCM1_SRC) == 0xA5A5u);
    CHECK(se.cmdCount == 8u);
    CHECK(se.cmd[0] == 0x00u && se.cmd[1] == 0x00u && se.cmd[2] == 0x4Cu && se.cmd[3] == 0x00u);
    CHECK(se.cmd[4] == 0x00u && se.cmd[5] == 0x00u && se.cmd[6] == 0xA5u && se.cmd[7] == 0xA5u);

    /* The bus stays usable for the next amplifier's read. */
    CHECK(geni_i2c_start_read_buffer(&geni, command, 4u, data, 4u) == 0);
    CHECK(Pump(&geni) == (UINT32)GeniDone);
    CHECK(dagu_cs35l41_be32_decode(data) == DAGU_CS35L41_DEVID_EXPECTED);

    /* (d) the documented boundary: 1..8 command bytes, so 9 is rejected, not truncated. */
    UINT8 nine[9] = {};
    CHECK(geni_i2c_start_read_buffer(&geni, nine, 9u, data, 4u) == -1);
    CHECK(!geni_i2c_busy(&geni));
}

int main()
{
    TestBe32();
    TestDevid();
    TestInitProgram();
    TestPowerPrograms();
    TestGeni4ByteFrames();
    std::printf("audio_amp_test: %u passed, %u failed\n", gPass, gFail);
    return gFail ? 1 : 0;
}
