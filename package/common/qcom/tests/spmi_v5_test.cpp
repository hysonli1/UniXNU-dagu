/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the shared SPMI v5 arbiter interface,
 * package/common/qcom/DaguSpmiV5.h. No IOKit, no PMIC, no device: a fake register file
 * answers the same four windows the board's device tree declares, so every path -- the
 * command word, the APID/owner resolution, the observer read, the chnls write, the write
 * gate and the STATUS ranking -- runs on the host.
 *
 * Build (macOS):
 *   clang++ -std=gnu++2b -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I package/common -I package/common/qcom \
 *       package/common/qcom/tests/spmi_v5_test.cpp
 *
 * The load-bearing anchors, each asserted below rather than commented:
 *   1. the four window bases and sizes are the ones fdt.dts:4144 declares, and every size
 *      reaches the last of 512 APIDs (core 0x1100 = 0x900 + 4*512, chnls 0x2000000 =
 *      0x10000*512, obsrvr 0x100000 = 16 EE blocks of 0x80*512);
 *   2. the command word for a one-byte EXT_READL of CHGR STATUS_1 (register 0x06) is
 *      0x08000060 -- the word the verified smb5 reader puts on the bus;
 *   3. the observer channel of APID 5 is obsrvr + 0x280 (0x0E600280), the write channel is
 *      chnls + 0x50000 (0x0C650000);
 *   4. writeByte() makes no bus access at all when the APID is not owned by EE 0. */
#include "DaguSpmiV5.h"

#include <cstdio>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failures;                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

/* Unsigned comparison helper: pinning a UINT32 against a literal must not depend on
 * integer-promotion luck, and a mismatch must print both sides in hex. */
static void check_u32(const char *what, UINT32 got, UINT32 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got 0x%08x want 0x%08x\n", __FILE__, line, what,
                    (unsigned)got, (unsigned)want);
    }
}

static void check_u64(const char *what, UINT64 got, UINT64 want, int line)
{
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s got 0x%llx want 0x%llx\n", __FILE__, line, what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

#define CHECK_U32(got, want) check_u32(#got, (UINT32)(got), (UINT32)(want), __LINE__)
#define CHECK_U64(got, want) check_u64(#got, (UINT64)(got), (UINT64)(want), __LINE__)
#define SECTION(name) std::printf("== %s\n", name)

/* ------------------------------------------------------------------------- */
/* a fake arbiter: four windows, a scripted STATUS word, a trace of accesses  */
/* ------------------------------------------------------------------------- */

struct TraceOp {
    ADDRESS address;
    UINT32 value;
};

struct Mock {
    ADDRESS coreBase;
    ADDRESS chnlsBase;
    ADDRESS obsBase;
    ADDRESS cnfgBase;

    /* "core" and "cnfg" are small real windows in the fake; index by byte offset / 4. */
    UINT32 core[0x1100 / 4];
    UINT32 cnfg[0x1000 / 4];

    /* Answer of one RDATA0 read. */
    UINT32 rdata;

    /* STATUS words handed out, one per poll, in order; the last one repeats forever. An
     * empty script means "DONE only" -- a healthy bus. */
    UINT32 status[8];
    UINTN statusLen;
    UINTN statusPos;
    UINT32 statusFallback;

    /* Every write the header performs, in order, so tests can assert both the value and
     * the ORDER (WDATA0 before CMD). */
    TraceOp writes[32];
    UINTN writeLen;

    UINTN reads;
    UINTN delayCount;
    UINTN fenceCount;
    UINTN stray; /* accesses outside the four windows: always a test failure */
};

static Mock *asMock(VOID *context)
{
    return static_cast<Mock *>(context);
}

static BOOL inWindow(ADDRESS address, ADDRESS base, UINT64 bytes)
{
    return (address >= base && address < base + (ADDRESS)bytes) ? TRUE : FALSE;
}

/* The one STATUS source both windows draw from. A suite drives a read (obsrvr) and a write
 * (chnls) at different times, so one script serves both: the words are handed out in order
 * and the last one repeats, which is how a bus that stays denied and a bus that recovers on
 * the fourth poll are both expressible. */
static UINT32 nextStatus(Mock *mock)
{
    UINT32 value;

    if (mock->statusLen == 0U) {
        return mock->statusFallback;
    }
    const UINT32 index = (mock->statusPos < mock->statusLen) ? (UINT32)mock->statusPos
                                                             : (UINT32)(mock->statusLen - 1U);
    value = mock->status[index];
    if (mock->statusPos < mock->statusLen) {
        ++mock->statusPos;
    }
    return value;
}

static UINT32 mockRead32(VOID *context, ADDRESS address)
{
    Mock *mock = asMock(context);

    ++mock->reads;

    if (inWindow(address, mock->coreBase, DAGU_SPMI_V5_CORE_BYTES)) {
        return mock->core[(address - mock->coreBase) / 4U];
    }
    /* The fake models only the ownership table's 0x1000 bytes of "cnfg"; using the real
     * 0x26000 window size here would let an out-of-table access index past the array. */
    if (inWindow(address, mock->cnfgBase, (UINT64)sizeof(mock->cnfg))) {
        return mock->cnfg[(address - mock->cnfgBase) / 4U];
    }
    if (inWindow(address, mock->obsBase, DAGU_SPMI_V5_OBSRVR_BYTES)) {
        const UINTN offset = (UINTN)(address - mock->obsBase) % DAGU_SPMI_V5_OBS_STRIDE;

        if (offset == DAGU_SPMI_V5_REG_STATUS) {
            return nextStatus(mock);
        }
        if (offset == DAGU_SPMI_V5_REG_RDATA0) {
            return mock->rdata;
        }
        return 0U;
    }
    if (inWindow(address, mock->chnlsBase, DAGU_SPMI_V5_CHNLS_BYTES)) {
        const UINTN offset = (UINTN)(address - mock->chnlsBase) % DAGU_SPMI_V5_CHNL_STRIDE;

        if (offset == DAGU_SPMI_V5_REG_STATUS) {
            return nextStatus(mock);
        }
        if (offset == DAGU_SPMI_V5_REG_RDATA0) {
            return mock->rdata;
        }
        return 0U;
    }

    ++mock->stray;
    return 0U;
}

static VOID mockWrite32(VOID *context, ADDRESS address, UINT32 value)
{
    Mock *mock = asMock(context);

    if (mock->writeLen < (sizeof(mock->writes) / sizeof(mock->writes[0]))) {
        mock->writes[mock->writeLen].address = address;
        mock->writes[mock->writeLen].value = value;
        ++mock->writeLen;
    }

    if (!inWindow(address, mock->coreBase, DAGU_SPMI_V5_CORE_BYTES) &&
        !inWindow(address, mock->cnfgBase, (UINT64)sizeof(mock->cnfg)) &&
        !inWindow(address, mock->obsBase, DAGU_SPMI_V5_OBSRVR_BYTES) &&
        !inWindow(address, mock->chnlsBase, DAGU_SPMI_V5_CHNLS_BYTES)) {
        ++mock->stray;
    }
}

static VOID mockUDelay(VOID *context, UINT32 microseconds)
{
    Mock *mock = asMock(context);

    ++mock->delayCount;
    (void)microseconds;
}

static VOID mockFence(VOID *context)
{
    Mock *mock = asMock(context);

    ++mock->fenceCount;
}

/* A bus over the fake, all four windows mapped, EE 0, healthy STATUS unless scripted. */
static VOID mockSetup(Mock *mock, DaguSpmiV5Bus *bus)
{
    *mock = Mock();
    mock->coreBase = (ADDRESS)0x0C440000ULL;
    mock->chnlsBase = (ADDRESS)0x0C600000ULL;
    mock->obsBase = (ADDRESS)0x0E600000ULL;
    mock->cnfgBase = (ADDRESS)0x0C40A000ULL;
    mock->core[DAGU_SPMI_V5_REG_VERSION / 4U] = 0x50000000U;
    mock->core[DAGU_SPMI_V5_REG_APID_CNT / 4U] = 0x40U;
    mock->statusFallback = DAGU_SPMI_V5_STATUS_DONE;
    mock->rdata = 0U;

    daguSpmiV5BusReset(bus);
    bus->core = mock->coreBase;
    bus->chnls = mock->chnlsBase;
    bus->obsrvr = mock->obsBase;
    bus->cnfg = mock->cnfgBase;
    bus->read32 = mockRead32;
    bus->write32 = mockWrite32;
    bus->udelay = mockUDelay;
    bus->fence = mockFence;
    bus->context = mock;
    bus->ee = DAGU_SPMI_V5_EE_AP;
    bus->apidCount = 0x40U;
}

/* Put one PPID->APID map entry in place, word for word the layout the kernel reads:
 * PPID in bits 19:8, BIT(24) set for the IRQ owner (the layout does not affect this
 * header, which only looks at the PPID field, but a real dump has it set). */
static VOID mockMapApid(Mock *mock, UINT32 apid, UINT32 ppid, UINT32 irqOwner)
{
    UINT32 entry = (ppid & DAGU_SPMI_V5_PPID_MASK) << DAGU_SPMI_V5_PPID_SHIFT;

    if (irqOwner != 0U) {
        entry |= DAGU_SPMI_V5_PPID_IRQ_OWNER;
    }
    mock->core[(DAGU_SPMI_V5_APID_MAP_BASE + (DAGU_SPMI_V5_APID_MAP_STRIDE * apid)) / 4U] = entry;
}

static VOID mockOwn(Mock *mock, UINT32 apid, UINT32 ownerEe)
{
    mock->cnfg[(DAGU_SPMI_V5_OWNERSHIP_BASE + (DAGU_SPMI_V5_APID_MAP_STRIDE * apid)) / 4U] = ownerEe;
}

static VOID mockStatusScript(Mock *mock, const UINT32 *words, UINTN count)
{
    for (UINTN i = 0; (i < count) && (i < (sizeof(mock->status) / sizeof(mock->status[0]))); ++i) {
        mock->status[i] = words[i];
    }
    mock->statusLen = count;
    mock->statusPos = 0U;
}

/* ------------------------------------------------------------------------- */
/* constants, cross-checked against the device tree and the kernel driver     */
/* ------------------------------------------------------------------------- */

static void testConstants(void)
{
    SECTION("constants: the four windows from fdt.dts:4144");

    CHECK_U64(DAGU_SPMI_V5_CORE_BASE, 0xc440000ULL);
    CHECK_U64(DAGU_SPMI_V5_CHNLS_BASE, 0xc600000ULL);
    CHECK_U64(DAGU_SPMI_V5_OBSRVR_BASE, 0xe600000ULL);
    CHECK_U64(DAGU_SPMI_V5_CNFG_BASE, 0xc40a000ULL);

    /* The sizes are not decoration: each one has to reach the last of 512 APIDs, and the
     * core size is the reason the PPID search can walk the whole range without leaving the
     * window (0x900 + 4 * 512 == 0x1100, which is why core is 0x1100 and not 0x1000). */
    CHECK_U64(DAGU_SPMI_V5_CORE_BYTES, 0x1100ULL);
    CHECK_U64(DAGU_SPMI_V5_CHNLS_BYTES, 0x2000000ULL);
    CHECK_U64(DAGU_SPMI_V5_OBSRVR_BYTES, 0x100000ULL);
    CHECK_U64(DAGU_SPMI_V5_CNFG_BYTES, 0x26000ULL);

    CHECK_U64(DAGU_SPMI_V5_CORE_BYTES,
              (UINT64)DAGU_SPMI_V5_APID_MAP_BASE +
                  (UINT64)DAGU_SPMI_V5_APID_MAP_STRIDE * (UINT64)DAGU_SPMI_V5_MAX_APIDS);
    CHECK_U64(DAGU_SPMI_V5_CHNLS_BYTES,
              (UINT64)DAGU_SPMI_V5_CHNL_STRIDE * (UINT64)DAGU_SPMI_V5_MAX_APIDS);
    /* "obsrvr" is sixteen EE blocks of 0x80 * 512 channels each; EE 0 lives in the first. */
    CHECK_U64(DAGU_SPMI_V5_OBSRVR_BYTES / DAGU_SPMI_V5_OBS_EE_STRIDE, 16ULL);
    CHECK_U64(DAGU_SPMI_V5_OBS_EE_STRIDE,
              (UINT64)DAGU_SPMI_V5_OBS_STRIDE * (UINT64)DAGU_SPMI_V5_MAX_APIDS);
    CHECK_U64(DAGU_SPMI_V5_OBSRVR_BYTES >=
                  (UINT64)DAGU_SPMI_V5_OBS_STRIDE * (UINT64)DAGU_SPMI_V5_MAX_APIDS,
              1ULL);
    /* The last map word a full-range search reads is core+0x10FC; four bytes of it end at
     * 0x1100, which is where the window ends. That is the whole justification for the size. */
    CHECK_U32(DAGU_SPMI_V5_APID_MAP_BASE + DAGU_SPMI_V5_APID_MAP_STRIDE *
                                           (DAGU_SPMI_V5_MAX_APIDS - 1U),
              0x10FCU);
    CHECK_U64((UINT64)DAGU_SPMI_V5_APID_MAP_BASE +
                  (UINT64)DAGU_SPMI_V5_APID_MAP_STRIDE * (UINT64)DAGU_SPMI_V5_MAX_APIDS,
              DAGU_SPMI_V5_CORE_BYTES);
    /* The ownership table is the only part of "cnfg" this header indexes. */
    CHECK_U64(DAGU_SPMI_V5_CNFG_BYTES > (UINT64)DAGU_SPMI_V5_OWNERSHIP_BASE +
                                            (UINT64)DAGU_SPMI_V5_APID_MAP_STRIDE *
                                                (UINT64)DAGU_SPMI_V5_MAX_APIDS,
              1ULL);

    SECTION("constants: channel registers, opcodes, status bits");

    CHECK_U32(DAGU_SPMI_V5_REG_CMD, 0x00U);
    CHECK_U32(DAGU_SPMI_V5_REG_CONFIG, 0x04U);
    CHECK_U32(DAGU_SPMI_V5_REG_STATUS, 0x08U);
    CHECK_U32(DAGU_SPMI_V5_REG_WDATA0, 0x10U);
    CHECK_U32(DAGU_SPMI_V5_REG_WDATA1, 0x14U);
    CHECK_U32(DAGU_SPMI_V5_REG_RDATA0, 0x18U);
    CHECK_U32(DAGU_SPMI_V5_REG_RDATA1, 0x1CU);

    CHECK_U32(DAGU_SPMI_V5_OP_EXT_WRITEL, 0U);
    CHECK_U32(DAGU_SPMI_V5_OP_EXT_READL, 1U);

    CHECK_U32(DAGU_SPMI_V5_STATUS_DONE, 1U << 0);
    CHECK_U32(DAGU_SPMI_V5_STATUS_FAILURE, 1U << 1);
    CHECK_U32(DAGU_SPMI_V5_STATUS_DENIED, 1U << 2);
    CHECK_U32(DAGU_SPMI_V5_STATUS_DROPPED, 1U << 3);
    CHECK_U32(DAGU_SPMI_V5_STATUS_ERROR_MASK,
              DAGU_SPMI_V5_STATUS_FAILURE | DAGU_SPMI_V5_STATUS_DENIED | DAGU_SPMI_V5_STATUS_DROPPED);

    CHECK_U32(DAGU_SPMI_V5_APID_MAP_BASE, 0x900U);
    CHECK_U32(DAGU_SPMI_V5_OWNERSHIP_BASE, 0x700U);
    CHECK_U32(DAGU_SPMI_V5_OWNER_EE_MASK, 0x7U);
    CHECK_U32(DAGU_SPMI_V5_CHNL_STRIDE, 0x10000U);
    CHECK_U32(DAGU_SPMI_V5_OBS_STRIDE, 0x80U);
    CHECK_U32(DAGU_SPMI_V5_OBS_EE_STRIDE, 0x10000U);
    CHECK_U32(DAGU_SPMI_V5_MAX_APIDS, 512U);
    CHECK_U32(DAGU_SPMI_V5_PPID_MASK, 0xFFFU);
    CHECK_U32(DAGU_SPMI_V5_MAX_POLLS, 1000U);
    CHECK_U32(DAGU_SPMI_V5_MAX_TRANS_BYTES, 8U);
}

/* ------------------------------------------------------------------------- */
/* the command word                                                          */
/* ------------------------------------------------------------------------- */

static void testCommand(void)
{
    SECTION("cmd: the verified smb5 read word");

    /* CHGR STATUS_1 is register 0x06 of SID 2, and the reader that already works on this
     * board puts exactly this word on the observer channel. If this check ever fails, the
     * shared header and DaguPmicPower.cpp have diverged. */
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x06U, 1U), 0x08000060U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x10U, 1U), 0x08000100U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x90U, 1U), 0x08000900U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_WRITEL, 0x46U, 1U), 0x00000460U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_WRITEL, 0x61U, 1U), 0x00000610U);

    SECTION("cmd: byte count 1..8 is count-1 in bits 2:0");
    for (UINT32 bytes = 1U; bytes <= 8U; ++bytes) {
        CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00U, bytes) & DAGU_SPMI_V5_CMD_BC_MASK,
                  bytes - 1U);
    }
    /* A zero-byte transfer does not exist, and the field cannot express nine. */
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00U, 0U) & DAGU_SPMI_V5_CMD_BC_MASK, 0U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00U, 9U) & DAGU_SPMI_V5_CMD_BC_MASK, 7U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00U, 0xFFFFU) & DAGU_SPMI_V5_CMD_BC_MASK,
              7U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00U, 8U), 0x08000007U);

    SECTION("cmd: the register field is 8 bits wide");
    /* A caller holding a full 16-bit PMIC address must still address the register the
     * peripheral sees, exactly like pmic_arb_fmt_cmd_v2's `addr & 0xff`. */
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x0106U, 1U), 0x08000060U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x01FFU, 1U), 0x08000FF0U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0x00FFU, 1U), 0x08000FF0U);
    /* The register offset lives in bits 11:4 and nothing else does: the SID is not in the
     * command on v5, the channel carries it, so bits 26:12 are always zero. */
    CHECK_U32((daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0xFFU, 1U) >> 4) & 0xFFU, 0xFFU);
    CHECK_U32((daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0xFFU, 1U) >> 12) & 0x7FFFU, 0U);
    CHECK_U32(daguSpmiV5Cmd(DAGU_SPMI_V5_OP_EXT_READL, 0xFFU, 1U) & 0x0FU, 0U);

    SECTION("cmd: opcode occupies bits 31:27 only");
    CHECK_U32(daguSpmiV5Cmd(0x1FU, 0x00U, 1U), 0xF8000000U);
    CHECK_U32(daguSpmiV5Cmd(0x20U, 0x00U, 1U), 0x00000000U); /* masked to five bits */
    CHECK_U32(daguSpmiV5Cmd(0xFFFFFFFFU, 0x00U, 1U), 0xF8000000U);
}

/* ------------------------------------------------------------------------- */
/* channel offsets, PPID, owner decode                                       */
/* ------------------------------------------------------------------------- */

static void testOffsets(void)
{
    SECTION("offsets: 0x10000 * apid for reads and writes");

    CHECK_U32(daguSpmiV5ChannelOffset(0U), 0x00000000U);
    CHECK_U32(daguSpmiV5ChannelOffset(1U), 0x00010000U);
    CHECK_U32(daguSpmiV5ChannelOffset(2U), 0x00020000U);
    CHECK_U32(daguSpmiV5ChannelOffset(5U), 0x00050000U);
    CHECK_U32(daguSpmiV5ChannelOffset(511U), 0x01FF0000U);
    CHECK_U32(DAGU_SPMI_V5_CHNLS_BASE + daguSpmiV5ChannelOffset(5U), 0x0C650000ULL);

    SECTION("offsets: 0x80 * apid for the observer, per EE");
    CHECK_U32(daguSpmiV5ObserverOffset(0U), 0x00000000U);
    CHECK_U32(daguSpmiV5ObserverOffset(1U), 0x00000080U);
    CHECK_U32(daguSpmiV5ObserverOffset(2U), 0x00000100U);
    CHECK_U32(daguSpmiV5ObserverOffset(5U), 0x00000280U);
    CHECK_U32(daguSpmiV5ObserverOffset(511U), 0x0000FF80U);
    /* The two layouts are not the same on v5 -- this is the whole reason both exist. */
    CHECK(daguSpmiV5ObserverOffset(5U) != daguSpmiV5ChannelOffset(5U));
    CHECK_U32(daguSpmiV5ObserverOffsetForEe(5U, 1U), 0x00010280U);
    CHECK_U32(daguSpmiV5ObserverOffsetForEe(5U, 2U), 0x00020280U);
    CHECK_U32(daguSpmiV5ObserverOffsetForEe(0U, 0U), 0x00000000U);
    CHECK_U32(DAGU_SPMI_V5_OBSRVR_BASE + daguSpmiV5ObserverOffset(5U), 0x0E600280ULL);

    SECTION("ppid: (sid << 8) | (peripheral address >> 8)");
    /* The four smb5 peripherals of PM8150B, from the verified charger reader. */
    CHECK_U32(daguSpmiV5Ppid(2U, 0x1000U), 0x210U);
    CHECK_U32(daguSpmiV5Ppid(2U, 0x1100U), 0x211U);
    CHECK_U32(daguSpmiV5Ppid(2U, 0x1300U), 0x213U);
    CHECK_U32(daguSpmiV5Ppid(2U, 0x1500U), 0x215U);
    /* The PM8150 PON block the Buttons module reads: SID 0, peripheral 0x800. */
    CHECK_U32(daguSpmiV5Ppid(0U, 0x0800U), 0x008U);
    CHECK_U32(daguSpmiV5Ppid(0xFU, 0xFF00U), 0xFFFU);
    /* The low eight bits of the peripheral address select a register, not a PPID. */
    CHECK_U32(daguSpmiV5Ppid(2U, 0x10FFU), 0x210U);
    /* SID is four bits: 0x12 and 0x2 name the same PMIC. */
    CHECK_U32(daguSpmiV5Ppid(0x12U, 0x1000U), 0x210U);

    SECTION("owner: low three bits of the cnfg word");
    for (UINT32 ee = 0U; ee < 8U; ++ee) {
        CHECK_U32(daguSpmiV5DecodeOwnerEe(ee), ee);
    }
    CHECK_U32(daguSpmiV5DecodeOwnerEe(0xFFFFFFF8U), 0U);
    CHECK_U32(daguSpmiV5DecodeOwnerEe(0x0EU), 6U);
    CHECK_U32(daguSpmiV5DecodeOwnerEe(0xFFFFFFFFU), 7U);
    CHECK_U32(daguSpmiV5DecodeOwnerEe(0x0EU) == DAGU_SPMI_V5_OWNER_AP ? 1U : 0U, 0U);
    CHECK_U32(DAGU_SPMI_V5_OWNER_AP, 0U);
    CHECK_U32(DAGU_SPMI_V5_OWNER_UNKNOWN, 0xFFU);
    CHECK_U32(DAGU_SPMI_V5_EE_AP, 0U);
}

/* ------------------------------------------------------------------------- */
/* STATUS ranking                                                            */
/* ------------------------------------------------------------------------- */

static void testStatusDecode(void)
{
    SECTION("status: DONE alone is success");
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE), (UINT32)DAGU_SPMI_V5_OK);
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | 0x400U), (UINT32)DAGU_SPMI_V5_OK);

    SECTION("status: each error bit names itself");
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED),
              (UINT32)DAGU_SPMI_V5_ERR_DENIED);
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE),
              (UINT32)DAGU_SPMI_V5_ERR_FAILURE);
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DROPPED),
              (UINT32)DAGU_SPMI_V5_ERR_DROPPED);

    SECTION("status: several error bits rank like pmic_arb_wait_for_done");
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED |
                                     DAGU_SPMI_V5_STATUS_FAILURE),
              (UINT32)DAGU_SPMI_V5_ERR_DENIED);
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE |
                                     DAGU_SPMI_V5_STATUS_DROPPED),
              (UINT32)DAGU_SPMI_V5_ERR_FAILURE);
    CHECK_U32(daguSpmiV5DecodeStatus(0xFFFFFFFFU), (UINT32)DAGU_SPMI_V5_ERR_DENIED);

    SECTION("status: no DONE is not finished");
    CHECK_U32(daguSpmiV5DecodeStatus(0U), (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    /* Error bits without DONE are a bus that never answered: the poll keeps waiting, so a
     * caller that stopped sees the timeout, not a half-reported failure. */
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_FAILURE), (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    CHECK_U32(daguSpmiV5DecodeStatus(DAGU_SPMI_V5_STATUS_DENIED), (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    CHECK_U32(daguSpmiV5DecodeStatus(0xE0U), (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);

    SECTION("status: the v5 version window");
    CHECK(daguSpmiV5VersionSupported(0x50000000U));
    CHECK(daguSpmiV5VersionSupported(0x50000001U));
    CHECK(daguSpmiV5VersionSupported(0x60000000U));
    CHECK(daguSpmiV5VersionSupported(0x6FFFFFFFU));
    CHECK(!daguSpmiV5VersionSupported(0x4FFFFFFFU));
    CHECK(!daguSpmiV5VersionSupported(0x70000000U));
    CHECK(!daguSpmiV5VersionSupported(0U));
    CHECK(!daguSpmiV5VersionSupported(0xFFFFFFFFU));
}

/* ------------------------------------------------------------------------- */
/* bus plumbing: reset, version, APID count                                   */
/* ------------------------------------------------------------------------- */

static void testBusPlumbing(void)
{
    Mock mock;
    DaguSpmiV5Bus bus;
    UINT32 version = 0xDEADBEEFU;

    SECTION("bus: reset leaves a bus that refuses everything, not one that faults");
    mockSetup(&mock, &bus);
    daguSpmiV5BusReset(&bus);
    CHECK(bus.core == (ADDRESS)0);
    CHECK(bus.chnls == (ADDRESS)0);
    CHECK(bus.obsrvr == (ADDRESS)0);
    CHECK(bus.cnfg == (ADDRESS)0);
    CHECK(bus.read32 == NULL);
    CHECK(bus.write32 == NULL);
    CHECK(bus.udelay == NULL);
    CHECK(bus.fence == NULL);
    CHECK(bus.context == NULL);
    CHECK_U32(bus.ee, DAGU_SPMI_V5_EE_AP);
    CHECK_U32(bus.apidCount, 0U);
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_OK);
    CHECK(!daguSpmiV5ReadByte(&bus, 0U, 0x06U, NULL));
    CHECK(!daguSpmiV5WriteByte(&bus, 0U, 0U, 0x06U, 0U));
    CHECK(!daguSpmiV5FindApid(&bus, 0x210U, NULL, NULL));
    CHECK_U32(daguSpmiV5ApidLimit(&bus), DAGU_SPMI_V5_MAX_APIDS);
    daguSpmiV5BusReset(NULL); /* must not fault */

    SECTION("bus: version and APID count come out of core");
    mockSetup(&mock, &bus);
    CHECK(daguSpmiV5ReadVersion(&bus, &version));
    CHECK_U32(version, 0x50000000U);
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_OK);

    mock.core[DAGU_SPMI_V5_REG_VERSION / 4U] = 0x60010000U;
    version = 0U;
    CHECK(daguSpmiV5ReadVersion(&bus, &version));
    CHECK_U32(version, 0x60010000U);

    mock.core[DAGU_SPMI_V5_REG_VERSION / 4U] = 0x40000000U; /* v3: observer layout unknown */
    CHECK(!daguSpmiV5ReadVersion(&bus, &version));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);
    mock.core[DAGU_SPMI_V5_REG_VERSION / 4U] = 0x70000000U; /* v6 */
    CHECK(!daguSpmiV5ReadVersion(&bus, &version));

    SECTION("bus: APID count is masked and validated");
    mockSetup(&mock, &bus);
    /* Only bits 10:0 are the count word; 0x140 = 320 mapped APIDs is a real number, and
     * the garbage above bit 11 must not become part of it. */
    mock.core[DAGU_SPMI_V5_REG_APID_CNT / 4U] = 0xABCD0140U;
    CHECK(daguSpmiV5RefreshApidCount(&bus));
    CHECK_U32(bus.apidCount, 0x140U);
    CHECK_U32(daguSpmiV5ApidLimit(&bus), 0x140U);

    mockSetup(&mock, &bus);
    mock.core[DAGU_SPMI_V5_REG_APID_CNT / 4U] = 0U;
    CHECK(!daguSpmiV5RefreshApidCount(&bus)); /* nothing mapped: no search can succeed */
    /* A refused count leaves the previous one alone rather than half-installing a new one;
     * the caller has the FALSE and is expected to use it. */
    CHECK_U32(bus.apidCount, 0x40U);

    mockSetup(&mock, &bus);
    mock.core[DAGU_SPMI_V5_REG_APID_CNT / 4U] = 0xFFFFFFFFU; /* 0x7FF = 2047 > 512 */
    CHECK(!daguSpmiV5RefreshApidCount(&bus));

    mockSetup(&mock, &bus);
    mock.core[DAGU_SPMI_V5_REG_APID_CNT / 4U] = 512U;
    CHECK(daguSpmiV5RefreshApidCount(&bus));
    CHECK_U32(bus.apidCount, 512U);
}

/* ------------------------------------------------------------------------- */
/* findApid                                                                  */
/* ------------------------------------------------------------------------- */

static void testFindApid(void)
{
    Mock mock;
    DaguSpmiV5Bus bus;
    UINT32 apid = 0xFFFFU;
    UINT32 owner = 0xFFFFU;

    SECTION("findApid: one map entry, owned by this EE");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 5U, 0x210U, 1U);
    mockOwn(&mock, 5U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0x210U, &apid, &owner));
    CHECK_U32(apid, 5U);
    CHECK_U32(owner, 0U);
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_OK);
    CHECK_U32(mock.stray, 0U);

    SECTION("findApid: an unmapped entry (word 0) is skipped");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 0U, 0x000U, 0U); /* all-zero word: APID 0 is unused */
    mockMapApid(&mock, 1U, 0x008U, 1U);
    mockOwn(&mock, 1U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0x008U, &apid, &owner));
    CHECK_U32(apid, 1U);

    SECTION("findApid: a later APID owned by this EE wins");
    /* Two APIDs for one PPID: the kernel keeps the one whose write_ee is its own, because
     * that is the only one it may write. */
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 2U, 0x213U, 0U);
    mockMapApid(&mock, 7U, 0x213U, 1U);
    mockOwn(&mock, 2U, 1U); /* owned by another EE */
    mockOwn(&mock, 7U, 0U); /* owned by the AP */
    CHECK(daguSpmiV5FindApid(&bus, 0x213U, &apid, &owner));
    CHECK_U32(apid, 7U);
    CHECK_U32(owner, 0U);

    SECTION("findApid: no APID owned by this EE keeps the first match");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 3U, 0x215U, 0U);
    mockMapApid(&mock, 4U, 0x215U, 0U);
    mockOwn(&mock, 3U, 1U);
    mockOwn(&mock, 4U, 2U);
    CHECK(daguSpmiV5FindApid(&bus, 0x215U, &apid, &owner));
    CHECK_U32(apid, 3U);
    CHECK_U32(owner, 1U);
    /* Step 1 of the charging bring-up asks exactly this question: is the peripheral still
     * owned by somebody else? owner != 0 answers yes, and a write then refuses. */
    CHECK(owner != DAGU_SPMI_V5_OWNER_AP);

    SECTION("findApid: no cnfg window means the owner cannot be stated");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 1U, 0x210U, 1U);
    bus.cnfg = (ADDRESS)0;
    CHECK(daguSpmiV5FindApid(&bus, 0x210U, &apid, &owner));
    CHECK_U32(apid, 1U);
    CHECK_U32(owner, DAGU_SPMI_V5_OWNER_UNKNOWN);

    SECTION("findApid: a PPID that is not mapped");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 1U, 0x210U, 1U);
    mockOwn(&mock, 1U, 0U);
    apid = 0xFFFFU;
    owner = 0xFFFFU;
    CHECK(!daguSpmiV5FindApid(&bus, 0x211U, &apid, &owner));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NO_APID);
    CHECK_U32(apid, 0U);    /* reset on entry, never a stale APID */
    CHECK_U32(owner, DAGU_SPMI_V5_OWNER_UNKNOWN);

    SECTION("findApid: the search stays inside apidCount");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 3U, 0x210U, 1U);
    mockOwn(&mock, 3U, 0U);
    bus.apidCount = 3U; /* APIDs 0..2 only */
    CHECK(!daguSpmiV5FindApid(&bus, 0x210U, &apid, &owner));
    bus.apidCount = 4U;
    CHECK(daguSpmiV5FindApid(&bus, 0x210U, &apid, &owner));
    CHECK_U32(apid, 3U);

    SECTION("findApid: arguments");
    mockSetup(&mock, &bus);
    CHECK(!daguSpmiV5FindApid(NULL, 0x210U, &apid, &owner));
    CHECK(!daguSpmiV5FindApid(&bus, 0x210U, NULL, &owner)); /* the APID is the whole point */
    /* A caller that only wants the owner still gets a result. */
    mockMapApid(&mock, 1U, 0x210U, 1U);
    mockOwn(&mock, 1U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0x210U, &apid, NULL));
    CHECK_U32(apid, 1U);
    /* ownerEe == NULL is allowed, a missing read32 is not. */
    bus.read32 = NULL;
    CHECK(!daguSpmiV5FindApid(&bus, 0x210U, &apid, &owner));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);

    SECTION("findApid: a full 512-APID walk stays inside the core window");
    /* The last APID is the interesting one: if the search ever read core+0x1100 the fake --
     * which is exactly as big as the real window -- would trip ASan, and the stray counter
     * would record an access outside all four windows. */
    mockSetup(&mock, &bus);
    bus.apidCount = 0U; /* unprobed: the limit falls back to PMIC_ARB_MAX_PERIPHS */
    mockMapApid(&mock, 511U, 0x2FFU, 1U);
    mockOwn(&mock, 511U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0x2FFU, &apid, &owner));
    CHECK_U32(apid, 511U);
    CHECK_U32(owner, 0U);
    CHECK_U32(mock.stray, 0U);

    SECTION("findApid: the PPID is compared on its low 12 bits");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 1U, 0x210U, 1U);
    mockOwn(&mock, 1U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0xFFFFF210U, &apid, &owner));
    CHECK_U32(apid, 1U);
}

/* ------------------------------------------------------------------------- */
/* observer read                                                             */
/* ------------------------------------------------------------------------- */

static void testReadByte(void)
{
    Mock mock;
    DaguSpmiV5Bus bus;
    UINT8 value = 0xAAU;

    SECTION("read: one byte out of the observer channel, EE 0");
    mockSetup(&mock, &bus);
    mock.rdata = 0x12345678U; /* only the low byte is the answer */
    CHECK(daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(value, 0x78U);
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_OK);
    CHECK_U32(bus.lastStatus, DAGU_SPMI_V5_STATUS_DONE);
    CHECK_U32(mock.writeLen, 1U);
    /* The command lands on obsrvr + 0x80 * apid, never on chnls and never on APID 0. */
    CHECK(mock.writes[0].address == DAGU_SPMI_V5_OBSRVR_BASE + daguSpmiV5ObserverOffset(5U));
    CHECK(mock.writes[0].address == (ADDRESS)0x0E600280ULL);
    CHECK_U32(mock.writes[0].value, 0x08000060U);
    CHECK_U32(mock.stray, 0U);
    CHECK_U32(mock.delayCount, 0U); /* DONE on the first poll: no delay at all */
    CHECK_U32(mock.fenceCount, 1U); /* the command write is fenced before the first poll */

    SECTION("read: the channel follows the execution environment");
    mockSetup(&mock, &bus);
    bus.ee = 1U;
    mock.rdata = 0x5AU;
    CHECK(daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(value, 0x5AU);
    /* obsrvr + 0x10000 * ee + 0x80 * apid */
    CHECK(mock.writes[0].address == (ADDRESS)(0x0E600000ULL + 0x10000ULL + 0x280ULL));

    SECTION("read: APID 0 addresses the first channel");
    mockSetup(&mock, &bus);
    mock.rdata = 0x01U;
    CHECK(daguSpmiV5ReadByte(&bus, 0U, 0x10U, &value));
    CHECK_U32(mock.writes[0].address, 0x0E600000U + DAGU_SPMI_V5_REG_CMD);
    CHECK_U32(mock.writes[0].value, 0x08000100U);

    SECTION("read: DONE|DENIED is a refusal, and the value is never written");
    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED};
        mockStatusScript(&mock, script, 1U);
    }
    value = 0xAAU;
    mock.rdata = 0x11U;
    CHECK(!daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_DENIED);
    CHECK_U32(bus.lastStatus, DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED);
    CHECK_U32(value, 0U); /* reset on entry: a failed read never publishes stale data */

    SECTION("read: DONE|FAILURE and DONE|DROPPED");
    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE};
        mockStatusScript(&mock, script, 1U);
    }
    CHECK(!daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_FAILURE);

    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DROPPED};
        mockStatusScript(&mock, script, 1U);
    }
    CHECK(!daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_DROPPED);

    SECTION("read: a slow bus is polled, not abandoned");
    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {0U, 0U, 0U, DAGU_SPMI_V5_STATUS_DONE};
        mockStatusScript(&mock, script, 4U);
    }
    mock.rdata = 0x34U;
    CHECK(daguSpmiV5ReadByte(&bus, 2U, 0x0DU, &value));
    CHECK_U32(value, 0x34U);
    CHECK_U32(mock.delayCount, 3U); /* three not-done polls, one delay each */

    SECTION("read: STATUS that is never done times out");
    mockSetup(&mock, &bus);
    mock.statusFallback = 0U;
    mock.statusLen = 0U;
    CHECK(!daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    CHECK_U32(bus.lastStatus, 0U);
    CHECK_U32(mock.delayCount, DAGU_SPMI_V5_MAX_POLLS);
    /* One command write, then exactly one STATUS read per poll: the timeout path costs
     * PMIC_ARB_TIMEOUT_US, no more. */
    CHECK_U32(mock.reads, DAGU_SPMI_V5_MAX_POLLS);

    SECTION("read: maxPolls bounds the wait");
    mockSetup(&mock, &bus);
    mock.statusFallback = 0U;
    mock.statusLen = 0U;
    bus.maxPolls = 3U;
    CHECK(!daguSpmiV5ReadByte(&bus, 5U, 0x06U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    CHECK_U32(mock.reads, 3U);
    CHECK_U32(mock.delayCount, 3U);

    SECTION("read: a NULL udelay still polls");
    mockSetup(&mock, &bus);
    bus.udelay = NULL;
    {
        const UINT32 script[] = {0U, 0U, DAGU_SPMI_V5_STATUS_DONE};
        mockStatusScript(&mock, script, 3U);
    }
    mock.rdata = 0x77U;
    CHECK(daguSpmiV5ReadByte(&bus, 1U, 0x00U, &value));
    CHECK_U32(value, 0x77U);
    CHECK_U32(mock.delayCount, 0U);

    SECTION("read: arguments and bounds");
    mockSetup(&mock, &bus);
    CHECK(!daguSpmiV5ReadByte(NULL, 0U, 0U, &value));
    CHECK(!daguSpmiV5ReadByte(&bus, 0U, 0U, NULL));
    bus.apidCount = 4U;
    CHECK(daguSpmiV5ReadByte(&bus, 3U, 0x00U, &value));
    CHECK(!daguSpmiV5ReadByte(&bus, 4U, 0x00U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);
    /* A missing observer window must not be dereferenced as address 0. */
    mockSetup(&mock, &bus);
    bus.obsrvr = (ADDRESS)0;
    CHECK(!daguSpmiV5ReadByte(&bus, 0U, 0x00U, &value));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);
    CHECK_U32(mock.writeLen, 0U);
    /* A read needs both halves of the MMIO pair: it writes the command. */
    mockSetup(&mock, &bus);
    bus.write32 = NULL;
    CHECK(!daguSpmiV5ReadByte(&bus, 0U, 0x00U, &value));
}

/* ------------------------------------------------------------------------- */
/* chnls write and the ownership gate                                        */
/* ------------------------------------------------------------------------- */

static void testWriteByte(void)
{
    Mock mock;
    DaguSpmiV5Bus bus;

    SECTION("write: WDATA0 goes in before CMD, on the chnls channel");
    mockSetup(&mock, &bus);
    CHECK(daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0xA5U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_OK);
    CHECK_U32(mock.writeLen, 2U);
    CHECK(mock.writes[0].address == (ADDRESS)(0x0C650000ULL + DAGU_SPMI_V5_REG_WDATA0));
    CHECK_U32(mock.writes[0].value, 0xA5U);
    CHECK(mock.writes[1].address == (ADDRESS)(0x0C650000ULL + DAGU_SPMI_V5_REG_CMD));
    CHECK_U32(mock.writes[1].value, 0x00000460U); /* EXT_WRITEL, register 0x46, one byte */
    CHECK_U32(mock.stray, 0U);
    /* The data is fenced before the command, and the command before the first poll. */
    CHECK_U32(mock.fenceCount, 2U);
    CHECK_U32(mock.delayCount, 0U);

    SECTION("write: the write channel is not the observer channel");
    mockSetup(&mock, &bus);
    CHECK(daguSpmiV5WriteByte(&bus, 1U, DAGU_SPMI_V5_OWNER_AP, 0x04U, 0x00U));
    CHECK(mock.writes[0].address == (ADDRESS)(0x0C600000ULL + 0x10000ULL + DAGU_SPMI_V5_REG_WDATA0));
    CHECK(mock.writes[0].address != DAGU_SPMI_V5_OBSRVR_BASE + daguSpmiV5ObserverOffset(1U));

    SECTION("write gate: a non-EE0 owner is refused before any register is touched");
    /* This is the hard gate. Not "the arbiter will deny it later" -- the caller's byte must
     * never reach the FIFO, because a mis-resolved APID writing somebody else's register is
     * the exact failure the gate exists to make impossible. */
    mockSetup(&mock, &bus);
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, 1U, 0x46U, 0xFFU));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    CHECK_U32(mock.writeLen, 0U);
    CHECK_U32(mock.reads, 0U);
    CHECK_U32(mock.delayCount, 0U);
    CHECK_U32(mock.fenceCount, 0U);

    for (UINT32 owner = 1U; owner < 8U; ++owner) {
        mockSetup(&mock, &bus);
        CHECK(!daguSpmiV5WriteByte(&bus, 5U, owner, 0x46U, 0xFFU));
        CHECK_U32(mock.writeLen, 0U);
        CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    }

    SECTION("write gate: unknown owner (0xFF) is refused");
    mockSetup(&mock, &bus);
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_UNKNOWN, 0x46U, 0xFFU));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    CHECK_U32(mock.writeLen, 0U);

    SECTION("write gate: a bus that is not EE 0 may not write either");
    /* The chnls layout is per-APID and the gate is the AP's EE. A caller that claims another
     * EE is not allowed to widen the gate by setting ownerEe to its own EE. */
    mockSetup(&mock, &bus);
    bus.ee = 1U;
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0xFFU));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    CHECK_U32(mock.writeLen, 0U);

    SECTION("write: the gate is checked before the APID bound");
    mockSetup(&mock, &bus);
    bus.apidCount = 4U;
    CHECK(!daguSpmiV5WriteByte(&bus, 99U, 1U, 0x46U, 0xFFU));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    CHECK(!daguSpmiV5WriteByte(&bus, 99U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0xFFU));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);
    CHECK_U32(mock.writeLen, 0U);

    SECTION("write: bus answers refuse the transaction");
    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED};
        mockStatusScript(&mock, script, 1U);
    }
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0x01U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_DENIED);
    CHECK_U32(bus.lastStatus, DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED);

    mockSetup(&mock, &bus);
    {
        const UINT32 script[] = {DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE};
        mockStatusScript(&mock, script, 1U);
    }
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0x01U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_FAILURE);

    mockSetup(&mock, &bus);
    mock.statusFallback = 0U;
    mock.statusLen = 0U;
    bus.maxPolls = 5U;
    CHECK(!daguSpmiV5WriteByte(&bus, 5U, DAGU_SPMI_V5_OWNER_AP, 0x46U, 0x01U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_TIMEOUT);
    CHECK_U32(mock.delayCount, 5U);

    SECTION("write: arguments");
    mockSetup(&mock, &bus);
    CHECK(!daguSpmiV5WriteByte(NULL, 0U, 0U, 0U, 0U));
    /* No chnls window: refuse rather than write to physical address 0. */
    bus.chnls = (ADDRESS)0;
    CHECK(!daguSpmiV5WriteByte(&bus, 0U, DAGU_SPMI_V5_OWNER_AP, 0x00U, 0x00U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_ARGUMENT);
    CHECK_U32(mock.writeLen, 0U);
    mockSetup(&mock, &bus);
    bus.write32 = NULL;
    CHECK(!daguSpmiV5WriteByte(&bus, 0U, DAGU_SPMI_V5_OWNER_AP, 0x00U, 0x00U));
}

/* ------------------------------------------------------------------------- */
/* the two real calls the modules actually make                              */
/* ------------------------------------------------------------------------- */

static void testEndToEnd(void)
{
    Mock mock;
    DaguSpmiV5Bus bus;
    UINT32 apid = 0U;
    UINT32 owner = 0U;
    UINT8 value = 0U;

    SECTION("end to end: smb5 CHGR STATUS_1 over PPID 0x210, as the charger reader does");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 5U, 0x210U, 1U);
    mockOwn(&mock, 5U, 0U);
    mock.rdata = 0x03U; /* FAST_CHARGE: stage 3 = fullon */

    CHECK(daguSpmiV5FindApid(&bus, daguSpmiV5Ppid(2U, 0x1000U), &apid, &owner));
    CHECK_U32(apid, 5U);
    CHECK_U32(owner, DAGU_SPMI_V5_OWNER_AP);
    CHECK(daguSpmiV5ReadByte(&bus, apid, 0x06U, &value));
    CHECK_U32(value, 0x03U);
    CHECK(mock.writes[0].address == (ADDRESS)0x0E600280ULL);
    CHECK_U32(mock.writes[0].value, 0x08000060U);
    CHECK_U32(mock.stray, 0U);

    SECTION("end to end: a PON register write the Buttons module would make");
    /* The gate that makes this legal is the ownership word, and the word says EE 0. */
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 3U, daguSpmiV5Ppid(0U, 0x0800U), 1U);
    mockOwn(&mock, 3U, 0U);
    CHECK(daguSpmiV5FindApid(&bus, 0x008U, &apid, &owner));
    CHECK_U32(apid, 3U);
    CHECK_U32(owner, DAGU_SPMI_V5_OWNER_AP);
    CHECK(daguSpmiV5WriteByte(&bus, apid, owner, 0x46U, 0x80U));
    CHECK(mock.writes[0].address == (ADDRESS)(0x0C600000ULL + 0x30000ULL + DAGU_SPMI_V5_REG_WDATA0));
    CHECK_U32(mock.writes[0].value, 0x80U);
    CHECK_U32(mock.writes[1].value, 0x00000460U);

    SECTION("end to end: the same PON APID owned by an EE means no write at all");
    mockSetup(&mock, &bus);
    mockMapApid(&mock, 3U, 0x008U, 1U);
    mockOwn(&mock, 3U, 2U);
    CHECK(daguSpmiV5FindApid(&bus, 0x008U, &apid, &owner));
    CHECK_U32(apid, 3U);
    CHECK_U32(owner, 2U);
    CHECK(!daguSpmiV5WriteByte(&bus, apid, owner, 0x46U, 0x80U));
    CHECK_U32(bus.lastError, (UINT32)DAGU_SPMI_V5_ERR_NOT_OWNER);
    CHECK_U32(mock.writeLen, 0U);
    /* ... but the read still works: observation needs no ownership. */
    mock.rdata = 0x2AU;
    CHECK(daguSpmiV5ReadByte(&bus, apid, 0x08U, &value));
    CHECK_U32(value, 0x2AU);
}

int main(void)
{
    testConstants();
    testCommand();
    testOffsets();
    testStatusDecode();
    testBusPlumbing();
    testFindApid();
    testReadByte();
    testWriteByte();
    testEndToEnd();

    if (g_failures != 0) {
        std::printf("spmi-v5: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("spmi-v5: all %d checks passed\n", g_checks);
    return 0;
}
