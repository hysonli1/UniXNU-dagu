// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for package/soc/Qcom/clk: KonaClkTable.h's numbers and QcomClk.cpp's three
// register sequences.
//
// What this suite is for, in order of what it would catch:
//
//   1. The vote register. qcomGccVoteSet() is the tree's only writer of 0x52008, and the failure
//      it has to make impossible is losing a neighbour's bit: the register enables every QUP
//      serial engine on the SoC at once, so a read-modify-write that drops a bit stops some other
//      driver's engine and looks like that driver's bug. The suite pre-loads a foreign bit,
//      votes, and requires it to survive -- twice, to show the operation is additive.
//   2. The branch halt predicate. CLK_OFF alone is not the answer on this controller: a NOC
//      branch keeps CLK_OFF set and reports "on" in bits 30:28, and a hardware-gated branch
//      reports a gate acknowledge in bit 1. Each of those is a separate case here, because each
//      of them is a real branch on this board that a naive poll times out on.
//   3. The GDSC sequence. SW_COLLAPSE out, PWR_ON in, on the way up; the reverse on the way down;
//      and a domain that never asserts PWR_ON must report the value it last saw, not just "no".
//   4. The table. Every offset in KonaClkTable.h is compared against the number it replaced
//      (gcc-kona.c's .enable_reg rows and the DT's qcom,gdsc@ nodes), so a transcription slip is
//      a test failure instead of a boot that hangs with a branch that "should" be running.
//
// The window half of the API runs over a DaguMmioWindow bound to a fake register file (the host
// binding DaguMmio exposes); the Io half runs over a model that can decide what a write means,
// which is the only way to model a halt bit that clears itself.
//
// Everything is -Wall -Wextra -Werror. No IOKit, no device.

#include "types.h"
#include "mmio/DaguMmio.h"
#include "clk/QcomClk.h"
#include "clk/KonaClkTable.h"

#include <cstdio>
#include <cstring>

namespace {

UINT32 gChecks = 0u;
UINT32 gFailures = 0u;

VOID Check(bool condition, const char *what)
{
    ++gChecks;
    if (!condition) {
        ++gFailures;
        std::printf("  FAIL %s\n", what);
    }
}

VOID CheckU32(UINT32 got, UINT32 want, const char *what)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        std::printf("  FAIL %s (got 0x%08x want 0x%08x)\n", what, got, want);
    }
}

VOID CheckU64(UINT64 got, UINT64 want, const char *what)
{
    ++gChecks;
    if (got != want) {
        ++gFailures;
        std::printf("  FAIL %s (got 0x%llx want 0x%llx)\n", what, (unsigned long long)got,
                    (unsigned long long)want);
    }
}

VOID Section(const char *name)
{
    std::printf("- %s\n", name);
}

/* ---------------------------------------------------------------------------------------------
 * A GCC register file, big enough for the largest offset the table names (0x9000C). The window
 * binding is DaguMmio's: the test owns the bytes, the module owns the window.
 * ------------------------------------------------------------------------------------------- */

constexpr UINT32 kFakeGccWords = QCOM_GCC_WINDOW_BYTES / 4u;

struct FakeGcc {
    UINT32 words[kFakeGccWords];
    DaguMmioWindow win;
};

FakeGcc gFake;

UINT32 *Reg(UINT32 offset)
{
    return &gFake.words[offset / 4u];
}

VOID GccReset()
{
    std::memset(gFake.words, 0, sizeof(gFake.words));
    std::memset(&gFake.win, 0, sizeof(gFake.win));
    Check(daguMmioBindHostWindow(&gFake.win, QCOM_GCC_BASE, gFake.words, sizeof(gFake.words)) != FALSE,
          "fake GCC window bound");
    Check(qcomClkBindHostWindow(&gFake.win) != FALSE, "QcomClk adopted the fake GCC window");
}

/* ---------------------------------------------------------------------------------------------
 * The Io-side model: a word whose meaning depends on what was written. This is how a halt bit
 * that clears itself, a NOC branch that never clears it, and a GDSC that powers up on request are
 * expressible at all.
 * ------------------------------------------------------------------------------------------- */

struct MockIo {
    /* Indexed by the real GCC offset, so a test can poke the same word the module will read
     * (QCOM_GCC_GDSCR_PCIE_0 and friends are way past word 8). */
    UINT32 regs[kFakeGccWords];
    UINT32 reads;
    UINT32 writes;
    /* branch behaviour */
    BOOL   branchRunsOnWrite;   /* TRUE: writing CLK_ENABLE clears CLK_OFF */
    BOOL   branchRunsForever;   /* TRUE: no matter what, the halt bit stays set (NOC/never-ready) */
    UINT32 branchNocOn;         /* 0x2 << 28 when the model reports NOC FSM "on" */
    UINT32 branchHwcgAck;       /* bit 1, the hardware-gate acknowledge */
    /* GDSC behaviour */
    BOOL   gdscFollowsCollapse; /* TRUE: PWR_ON reflects !SW_COLLAPSE after the write */
    BOOL   gdscStuck;           /* TRUE: PWR_ON never comes up */
    /* vote behaviour */
    BOOL   voteDropsWrites;     /* TRUE: the register reads back 0 (a gated-off vote register) */
    /* last read delay: the number of reads before the model starts answering "ready" */
    UINT32 readyAfterReads;
};

MockIo gMock;

UINT32 mockRd(VOID *ctx, UINT32 offset)
{
    MockIo *m = static_cast<MockIo *>(ctx);
    UINT32 index = offset / 4u;
    UINT32 value;

    m->reads++;
    if (index >= kFakeGccWords) return 0u;
    value = m->regs[index];

    if (offset == QCOM_GCC_GDSCR_PCIE_0) {
        if (m->gdscStuck) {
            value &= ~QCOM_GDSC_PWR_ON;
        } else if (m->gdscFollowsCollapse && m->reads > m->readyAfterReads) {
            value = (value & ~QCOM_GDSC_PWR_ON);
            if ((value & QCOM_GDSC_SW_COLLAPSE) == 0u) value |= QCOM_GDSC_PWR_ON;
        }
        m->regs[index] = value;
        return value;
    }

    if (offset == QCOM_GCC_PCIE_0_SLV_AXI_CBCR) {
        value &= ~(QCOM_CBCR_CLK_OFF | QCOM_CBCR_HWCG_ACK);
        if (m->branchHwcgAck != 0u) value |= QCOM_CBCR_HWCG_ACK;
        if ((m->branchRunsForever == FALSE) && (m->branchRunsOnWrite != FALSE) &&
            ((m->regs[index] & QCOM_CBCR_ENABLE) != 0u) && (m->reads > m->readyAfterReads)) {
            /* running: CLK_OFF clear */
        } else if (m->branchNocOn != 0u) {
            /* A NOC status word: the state is the FSM field, not bit 31. */
            value |= m->branchNocOn;
        } else {
            value |= QCOM_CBCR_CLK_OFF;
        }
        m->regs[index] = value;
        return value;
    }

    if (offset == QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE) {
        return (m->voteDropsWrites != FALSE) ? 0u : value;
    }
    return value;
}

VOID mockWr(VOID *ctx, UINT32 offset, UINT32 value)
{
    MockIo *m = static_cast<MockIo *>(ctx);
    UINT32 index = offset / 4u;

    m->writes++;
    if (index >= kFakeGccWords) return;
    m->regs[index] = value;
}

QcomRegIo mockBackend()
{
    QcomRegIo io;
    io.ctx = &gMock;
    io.rd32 = mockRd;
    io.wr32 = mockWr;
    io.udelay = nullptr;
    return io;
}

/* =============================================================================================
 * 1. The table
 * ============================================================================================= */

VOID TableFacts()
{
    Section("table");

    CheckU64(QCOM_GCC_BASE, 0x00100000ull, "GCC base");
    /* The DT's own reg length. Anything smaller cuts off pcie_tbu_clk at 0x9000C. */
    CheckU32(QCOM_GCC_WINDOW_BYTES, 0x001F0000u, "GCC window is the DT's reg length");
    Check(QCOM_GCC_WINDOW_BYTES > QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR,
          "the highest offset in the table is inside the window");
    CheckU32(QCOM_GCC_QUP_WINDOW_BYTES, 0x00060000u, "QUP-only window kept for the 0x52008 voters");
    Check(QCOM_GCC_QUP_WINDOW_BYTES > QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE,
          "the vote register is inside the QUP-only window");

    CheckU32(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 0x00052008u, "the one QUP vote register");
    CheckU32(QCOM_GCC_APCS_GPLL_ENA_VOTE, 0x00052000u, "the GPLL0 vote register");
    CheckU32(QCOM_GCC_GPLL0_VOTE, 1u, "GPLL0 vote is bit 0");
    CheckU32(QCOM_GCC_GPLL_LOCK_DET, 0x80000000u, "lock-detect is bit 31 of GCC+0");

    /* Every wrap bit against gcc-kona.c's enable_mask rows. These are the numbers that used to be
       transcribed in three headers, so they are checked one by one rather than as a mask. */
    CheckU32(QCOM_GCC_VOTE_WRAP0_M_AHB, 1u << 6, "wrap0 m_ahb BIT(6)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_S_AHB, 1u << 7, "wrap0 s_ahb BIT(7)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_CORE, 1u << 8, "wrap0 core BIT(8)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_CORE_2X, 1u << 9, "wrap0 core_2x BIT(9)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_S0, 1u << 10, "wrap0 s0 BIT(10)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_S4, 1u << 14, "wrap0 s4 BIT(14)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_S7, 1u << 17, "wrap0 s7 BIT(17)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_CORE_2X, 1u << 18, "wrap1 core_2x BIT(18)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_CORE, 1u << 19, "wrap1 core BIT(19)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_M_AHB, 1u << 20, "wrap1 m_ahb BIT(20)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_S_AHB, 1u << 21, "wrap1 s_ahb BIT(21)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_S1, 1u << 23, "wrap1 s1 BIT(23)");
    CheckU32(QCOM_GCC_VOTE_WRAP1_S5, 1u << 27, "wrap1 s5 BIT(27)");
    CheckU32(QCOM_GCC_VOTE_WRAP0_FABRIC, 0x3C0u, "wrap0 fabric = m_ahb|s_ahb|core|core_2x");
    CheckU32(QCOM_GCC_VOTE_WRAP1_FABRIC, 0x003C0000u, "wrap1 fabric");

    /* PCIe0's six bits: 0..5 with bit 4 = pipe. The whole point of the row set is that it is
       contiguous except for the pipe branch, which Phase A never votes. */
    CheckU32(QCOM_GCC_VOTE_PCIE0_SLV_AXI, 0x01u, "pcie0 slv_axi BIT(0)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_MSTR_AXI, 0x02u, "pcie0 mstr_axi BIT(1)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_CFG_AHB, 0x04u, "pcie0 cfg_ahb BIT(2)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_AUX, 0x08u, "pcie0 aux BIT(3)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_PIPE, 0x10u, "pcie0 pipe BIT(4)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_SLV_Q2A, 0x20u, "pcie0 slv_q2a BIT(5)");
    CheckU32(QCOM_GCC_VOTE_PCIE0_ALL, 0x3Fu, "pcie0 vote mask");

    CheckU32(QCOM_CBCR_ENABLE, 1u, "CBCR enable is bit 0");
    CheckU32(QCOM_CBCR_HWCG_ACK, 2u, "CBCR hardware-gate ack is bit 1");
    CheckU32(QCOM_CBCR_CLK_OFF, 0x80000000u, "CLK_OFF is bit 31");
    CheckU32(QCOM_CBCR_NOC_FSM_STATUS_ON, 0x20000000u, "NOC FSM ON is 0x2 in bits 30:28");

    CheckU32(QCOM_GDSC_SW_COLLAPSE, 1u, "SW_COLLAPSE is bit 0");
    CheckU32(QCOM_GDSC_PWR_ON, 0x80000000u, "PWR_ON is bit 31");

    Section("table: branch rows");
    CheckU32(QCOM_CLK_BRANCH_COUNT, 10u, "ten PCIe0 branches");
    for (UINT32 i = 0u; i < QCOM_CLK_BRANCH_COUNT; i++) {
        const QcomClkBranchRow &row = kQcomClkPcie0Branches[i];
        Check(row.name != nullptr, "branch row has a name");
        Check(row.offset != 0u, "branch row has a CBCR offset");
        Check((row.enableBit < 32u), "branch row's enable bit is inside the register");
        /* The five voted branches gate through 0x52008; the five direct ones through their own
           CBCR. Anything else would mean an offset from a different block slipped in. */
        if (i < 5u) {
            CheckU32(row.enableReg, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE,
                     "voted branch gates through 0x52008");
            CheckU32(row.enableBit, (i == 4u) ? 5u : i, "voted branch's own bit");
        } else {
            CheckU32(row.enableReg, row.offset, "direct branch gates through its own CBCR");
            CheckU32(row.enableBit, 0u, "direct branch's own enable bit");
        }
        Check((row.offset & 0x3u) == 0u, "branch row's CBCR is 4-byte aligned");
        Check(row.offset < QCOM_GCC_WINDOW_BYTES, "branch row's CBCR is inside the GCC window");
    }
    CheckU32(kQcomClkPcie0Branches[5].offset, QCOM_GCC_PCIE_PHY_AUX_CBCR, "row 5 = pcie_phy_aux");
    CheckU32(kQcomClkPcie0Branches[6].offset, QCOM_GCC_PCIE_0_REFGEN_CBCR, "row 6 = pcie0_refgen");
    CheckU32(kQcomClkPcie0Branches[7].offset, QCOM_GCC_PCIE_WIFI_CLKREF_EN,
             "row 7 = pcie_wifi_clkref");
    CheckU32(kQcomClkPcie0Branches[8].offset, QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR, "row 8 = pcie_tbu");
    CheckU32(kQcomClkPcie0Branches[9].offset, QCOM_GCC_DDRSS_PCIE_SF_TBU_CBCR,
             "row 9 = ddrss_pcie_sf_tbu");
    Check(kQcomClkPcie0Branches[0].hwcg && kQcomClkPcie0Branches[2].hwcg,
          "slv_axi and cfg_ahb are the hardware-gated rows");
    Check(!kQcomClkPcie0Branches[1].hwcg, "mstr_axi is not");

    Section("table: GDSC rows");
    CheckU32(QCOM_GDSC_ROW_COUNT, 7u, "seven GCC power domains");
    for (UINT32 i = 0u; i < QCOM_GDSC_ROW_COUNT; i++) {
        const QcomGdscRow &row = kQcomGdscRows[i];
        Check(row.name != nullptr, "GDSC row has a name");
        /* The identity the DT node and the GCC regmap share: absolute == base + offset. This is
           what makes the row checkable against fdt.dts instead of against itself. */
        CheckU64(qcomGccAbs(row.gdscr), row.absolute, "GDSC absolute == GCC + offset");
        CheckU32(row.gdscr & 0x3u, 0u, "a GDSCR control word is 4-byte aligned");
    }
    CheckU64(kQcomGdscRows[0].absolute, 0x0016B004ull, "pcie_0_gdsc as the DT spells it");
    CheckU64(kQcomGdscRows[4].absolute, 0x00177004ull, "ufs_phy_gdsc as the DT spells it");
    CheckU32(kQcomGdscRows[0].gdscr, 0x0006B004u, "pcie_0_gdscr inside GCC");

    /* VideoCC is a different controller: its GDSCs must not be reachable through qcomGccAbs. */
    Check(QCOM_VIDEO_CC_GDSCR_MVS0 < QCOM_VIDEO_CC_WINDOW_BYTES, "MVS0 inside videocc");
    Check(QCOM_VIDEO_CC_GDSCR_MVS1C < QCOM_VIDEO_CC_WINDOW_BYTES, "MVS1C inside videocc");
}

/* =============================================================================================
 * 2. The vote register
 * ============================================================================================= */

VOID VoteTests()
{
    Section("vote");

    GccReset();
    /* A neighbour's bit, already voted by whoever came before us in the boot. */
    *Reg(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE) = QCOM_GCC_VOTE_WRAP0_S4;
    UINT32 readback = 0u;
    Check(qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_ALL, &readback) !=
              FALSE,
          "vote the six PCIe0 bits");
    CheckU32(readback, QCOM_GCC_VOTE_WRAP0_S4 | QCOM_GCC_VOTE_PCIE0_ALL,
             "readback carries our bits and the neighbour's");
    CheckU32(*Reg(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE), 0x0000403Fu, "the register really holds both");

    /* Additive, not "last writer wins". */
    Check(qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP1_CORE, &readback) !=
              FALSE,
          "vote a second group");
    CheckU32(readback, 0x0008403Fu, "the first group is still there");
    /* Idempotent: voting the same bits twice does not clear anything. */
    Check(qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_ALL, &readback) !=
              FALSE,
          "re-vote the same bits");
    CheckU32(readback, 0x0008403Fu, "re-voting is idempotent");

    /* A zero vote is a caller bug, not a no-op. */
    Check(qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 0u, &readback) == FALSE,
          "bits == 0 is refused");
    CheckU32(readback, 0u, "a refused vote does not report a readback");

    /* The other vote register works the same way (GPLL0). */
    Check(qcomGccVoteSet(QCOM_GCC_APCS_GPLL_ENA_VOTE, QCOM_GCC_GPLL0_VOTE, &readback) != FALSE,
          "vote GPLL0");
    CheckU32(*Reg(QCOM_GCC_APCS_GPLL_ENA_VOTE), 1u, "GPLL0 vote landed in its own register");

    /* A vote register whose clock is gated off reads back 0: the call must say so rather than
       hand back "voted". */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.voteDropsWrites = TRUE;
    QcomRegIo io = mockBackend();
    UINT32 dropped = 0u;
    Check(qcomGccVoteSetIo(&io, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_ALL,
                           &dropped) == FALSE,
          "a readback that lost the bits is a failure");
    CheckU32(dropped, 0u, "and the readback says why");

    /* Argument guards. */
    Check(qcomGccVoteSetIo(nullptr, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 1u, nullptr) == FALSE,
          "NULL backend refused");
    QcomRegIo partial;
    partial.ctx = &gMock;
    partial.rd32 = nullptr;
    partial.wr32 = mockWr;
    partial.udelay = nullptr;
    Check(qcomGccVoteSetIo(&partial, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 1u, nullptr) == FALSE,
          "a backend without a reader refused");

    /* Monotonic by construction: the only write is `read | bits`. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.regs[QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE / 4u] = 0xFFFFFFFFu;
    io = mockBackend();
    Check(qcomGccVoteSetIo(&io, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_AUX,
                           &readback) != FALSE,
          "vote over a full register");
    CheckU32(readback, 0xFFFFFFFFu, "an all-ones register stays all ones (nothing is cleared)");
}

/* =============================================================================================
 * 3. The branch halt predicate and the enable sequence
 * ============================================================================================= */

VOID BranchPredicate()
{
    Section("branch: predicate");

    /* CLK_OFF clear -> running. */
    Check(qcomClkBranchRunning(0u, FALSE) != FALSE, "0x0 is running");
    Check(qcomClkBranchRunning(QCOM_CBCR_ENABLE, FALSE) != FALSE, "enable set, halt clear is running");
    /* CLK_OFF set -> not running... */
    Check(qcomClkBranchRunning(QCOM_CBCR_CLK_OFF, FALSE) == FALSE, "CLK_OFF alone is not running");
    /* The NOC arm: a halt register that is the NOC's own status word reads 0x2 in bits 30:28 for
       "on", with CLK_OFF clear. */
    Check(qcomClkBranchRunning(QCOM_CBCR_NOC_FSM_STATUS_ON, FALSE) != FALSE,
          "a NOC status word reading ON is running");
    Check(qcomClkBranchRunning(QCOM_CBCR_CLK_OFF | (0x1u << QCOM_CBCR_NOC_FSM_STATUS_SHIFT),
                               FALSE) == FALSE,
          "a NOC FSM that is not ON is not running");
    /* And the reference's own consequence: the masked nibble can only equal ON when CLK_OFF is
       clear, so a halt-forced branch is halted whatever its FSM field says. */
    Check(qcomClkBranchRunning(QCOM_CBCR_CLK_OFF | QCOM_CBCR_NOC_FSM_STATUS_ON, FALSE) == FALSE,
          "CLK_OFF set stays halted even with the FSM field reading ON");
    /* Hardware clock gating: the gate acknowledge stands in for the halt bit, but only when the
       caller said the branch is hardware-gated. */
    Check(qcomClkBranchRunning(QCOM_CBCR_CLK_OFF | QCOM_CBCR_HWCG_ACK, TRUE) != FALSE,
          "hwcg ack is running when hwcgOk");
    Check(qcomClkBranchRunning(QCOM_CBCR_CLK_OFF | QCOM_CBCR_HWCG_ACK, FALSE) == FALSE,
          "hwcg ack is NOT running when the caller did not ask for it");
    /* CLK_OFF must not be confused with a random high bit. */
    Check(qcomClkBranchRunning(0x40000000u, FALSE) != FALSE, "bit 30 alone leaves CLK_OFF clear");
}

VOID BranchEnableWindow()
{
    Section("branch: window backend");

    GccReset();
    /* Already running: the write sets CLK_ENABLE, the first read sees CLK_OFF clear. */
    Check(qcomClkEnableBranch(&gFake.win, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 10u, nullptr) != FALSE,
          "an already-running branch comes up");
    CheckU32(*Reg(QCOM_GCC_PCIE_0_SLV_AXI_CBCR) & QCOM_CBCR_ENABLE, QCOM_CBCR_ENABLE,
             "and CLK_ENABLE was written anyway");

    /* A branch that never reports running exhausts its budget and fails. Plain memory cannot
       clear CLK_OFF, so this is exactly that branch. */
    *Reg(QCOM_GCC_PCIE_0_MSTR_AXI_CBCR) = QCOM_CBCR_CLK_OFF;
    Check(qcomClkEnableBranch(&gFake.win, QCOM_GCC_PCIE_0_MSTR_AXI_CBCR, FALSE, 8u, nullptr) == FALSE,
          "a halted branch times out");
    CheckU32(*Reg(QCOM_GCC_PCIE_0_MSTR_AXI_CBCR) & QCOM_CBCR_ENABLE, QCOM_CBCR_ENABLE,
             "the enable bit was still written");

    /* NULL window / argument guards. */
    Check(qcomClkEnableBranch(nullptr, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 4u, nullptr) == FALSE,
          "NULL window refused");
    /* A window that is not READY, or an offset outside the window, must be refused: an access
       outside would read 0, and a 0 CBCR means "running", i.e. a false success. */
    DaguMmioWindow cold;
    std::memset(&cold, 0, sizeof(cold));
    cold.phys = QCOM_GCC_BASE;
    cold.bytes = QCOM_GCC_WINDOW_BYTES;
    cold.va = reinterpret_cast<volatile UINT8 *>(gFake.words);
    Check(qcomClkEnableBranch(&cold, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 4u, nullptr) == FALSE,
          "a window that is not READY is refused");
    Check(qcomClkEnableBranch(&gFake.win, QCOM_GCC_WINDOW_BYTES, FALSE, 4u, nullptr) == FALSE,
          "an offset outside the window is refused");
}

VOID BranchEnableIo()
{
    Section("branch: io backend");

    /* Ready on the first read after the write. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.branchRunsOnWrite = TRUE;
    QcomRegIo io = mockBackend();
    Check(qcomClkEnableBranchIo(&io, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 16u, 1u, nullptr) != FALSE,
          "the branch comes up");
    CheckU32(gMock.writes, 1u, "exactly one write (the enable)");
    CheckU32(gMock.regs[QCOM_GCC_PCIE_0_SLV_AXI_CBCR / 4u] & QCOM_CBCR_ENABLE, QCOM_CBCR_ENABLE,
             "CLK_ENABLE set");

    /* Ready on the third read: the poll has to keep reading. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.branchRunsOnWrite = TRUE;
    gMock.readyAfterReads = 2u;
    io = mockBackend();
    Check(qcomClkEnableBranchIo(&io, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 16u, 1u, nullptr) != FALSE,
          "a branch that takes a few reads still comes up");
    Check(gMock.reads >= 3u, "the poll read at least three times");

    /* Never ready: the budget must be spent, not ignored. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.branchRunsForever = TRUE;
    io = mockBackend();
    Check(qcomClkEnableBranchIo(&io, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 5u, 1u, nullptr) == FALSE,
          "a branch that never halts times out");
    Check(gMock.reads <= 7u, "and the timeout stopped the poll (no unbounded loop)");

    /* A NOC branch: CLK_OFF stays set, the FSM field says on. This is the case a naive poll gets
       wrong. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.branchNocOn = QCOM_CBCR_NOC_FSM_STATUS_ON;
    io = mockBackend();
    Check(qcomClkEnableBranchIo(&io, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 4u, 1u, nullptr) != FALSE,
          "a NOC branch counts as running");
    /* Two reads: the read-modify-write's own read, then the "is it already running?" predicate
       read. A branch that needs polling reads more; this one must not. */
    CheckU32(gMock.reads, 2u, "and a NOC branch is ready on the first predicate read");

    /* Hardware-gated: no wait at all. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.branchRunsForever = TRUE;
    gMock.branchHwcgAck = QCOM_CBCR_HWCG_ACK;
    io = mockBackend();
    Check(qcomClkEnableBranchIo(&io, QCOM_GCC_PCIE_0_CFG_AHB_CBCR, TRUE, 4u, 1u, nullptr) != FALSE,
          "a hwcg branch comes up immediately");
    CheckU32(gMock.reads, 2u, "and it took the RMW read plus one predicate read, no polling");

    Check(qcomClkEnableBranchIo(nullptr, QCOM_GCC_PCIE_0_SLV_AXI_CBCR, FALSE, 4u, 1u, nullptr) == FALSE,
          "NULL backend refused");
}

/* =============================================================================================
 * 4. The GDSC sequence
 * ============================================================================================= */

VOID GdscTests()
{
    Section("gdsc");

    /* Window backend: memory that already reports PWR_ON (the domain the bootloader left on). */
    GccReset();
    *Reg(QCOM_GCC_GDSCR_PCIE_0) = QCOM_GDSC_PWR_ON | QCOM_GDSC_SW_COLLAPSE;
    Check(qcomGdscSet(&gFake.win, QCOM_GCC_GDSCR_PCIE_0, TRUE, 8u, nullptr) != FALSE,
          "enable sees PWR_ON and succeeds");
    CheckU32(*Reg(QCOM_GCC_GDSCR_PCIE_0) & QCOM_GDSC_SW_COLLAPSE, 0u, "SW_COLLAPSE was cleared");
    CheckU32(*Reg(QCOM_GCC_GDSCR_PCIE_0) & QCOM_GDSC_PWR_ON, QCOM_GDSC_PWR_ON, "PWR_ON untouched");

    /* Plain memory cannot raise PWR_ON, so a domain that is off stays off: the call must fail,
       and must not report a success it did not see. */
    GccReset();
    Check(qcomGdscSet(&gFake.win, QCOM_GCC_GDSCR_UFS_PHY, TRUE, 4u, nullptr) == FALSE,
          "a domain that never powers up fails");

    /* Disable on the window path: PWR_ON is already clear in plain memory, so the sequence is
       "set SW_COLLAPSE, observe it went away". */
    GccReset();
    Check(qcomGdscSet(&gFake.win, QCOM_GCC_GDSCR_USB30_PRIM, FALSE, 4u, nullptr) != FALSE,
          "disable succeeds once PWR_ON is clear");
    CheckU32(*Reg(QCOM_GCC_GDSCR_USB30_PRIM) & QCOM_GDSC_SW_COLLAPSE, QCOM_GDSC_SW_COLLAPSE,
             "SW_COLLAPSE was set");

    /* The modelled domain: PWR_ON follows the collapse request, so both directions are exercised
       against something that behaves like the hardware. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.gdscFollowsCollapse = TRUE;
    QcomRegIo io = mockBackend();
    UINT32 last = 0xDEADu;
    Check(qcomGdscSetIo(&io, QCOM_GCC_GDSCR_PCIE_0, TRUE, 8u, 1u, nullptr, &last) != FALSE,
          "modelled enable succeeds");
    CheckU32(last & QCOM_GDSC_PWR_ON, QCOM_GDSC_PWR_ON, "and reports PWR_ON");
    CheckU32(last & QCOM_GDSC_SW_COLLAPSE, 0u, "with the collapse request gone");

    std::memset(&gMock, 0, sizeof(gMock));
    gMock.gdscFollowsCollapse = TRUE;
    gMock.regs[QCOM_GCC_GDSCR_PCIE_0 / 4u] = QCOM_GDSC_PWR_ON; /* powered on to begin with */
    io = mockBackend();
    Check(qcomGdscSetIo(&io, QCOM_GCC_GDSCR_PCIE_0, FALSE, 8u, 1u, nullptr, &last) != FALSE,
          "modelled disable succeeds");
    CheckU32(last & QCOM_GDSC_PWR_ON, 0u, "PWR_ON went away");
    CheckU32(last & QCOM_GDSC_SW_COLLAPSE, QCOM_GDSC_SW_COLLAPSE, "SW_COLLAPSE is set");

    /* A stuck domain: the last value read is reported, so the log can say what it saw. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.gdscFollowsCollapse = TRUE;
    gMock.gdscStuck = TRUE;
    io = mockBackend();
    Check(qcomGdscSetIo(&io, QCOM_GCC_GDSCR_UFS_PHY, TRUE, 4u, 1u, nullptr, &last) == FALSE,
          "a stuck domain fails");
    CheckU32(last & QCOM_GDSC_PWR_ON, 0u, "and outLast says PWR_ON never arrived");

    /* Only SW_COLLAPSE is written: the wait-cycle fields some domains carry must survive. */
    std::memset(&gMock, 0, sizeof(gMock));
    gMock.gdscFollowsCollapse = TRUE;
    gMock.regs[QCOM_GCC_GDSCR_PCIE_0 / 4u] = (0x2u << 20) | (0x8u << 16) | (0x2u << 12);
    io = mockBackend();
    Check(qcomGdscSetIo(&io, QCOM_GCC_GDSCR_PCIE_0, TRUE, 8u, 1u, nullptr, nullptr) != FALSE,
          "enable with the wait fields set");
    CheckU32(gMock.regs[QCOM_GCC_GDSCR_PCIE_0 / 4u] & 0x00FFF000u, 0x00282000u,
             "the wait-cycle fields were preserved");

    Check(qcomGdscSetIo(nullptr, QCOM_GCC_GDSCR_PCIE_0, TRUE, 4u, 1u, nullptr, nullptr) == FALSE,
          "NULL backend refused");
    Check(qcomGdscSet(nullptr, QCOM_GCC_GDSCR_PCIE_0, TRUE, 4u, nullptr) == FALSE,
          "NULL window refused");
}

/* =============================================================================================
 * 5. Window ownership
 * ============================================================================================= */

VOID WindowTests()
{
    Section("window");

    GccReset();
    Check(qcomGccWindow() == &gFake.win, "the bound window is the one the module uses");
    Check(qcomGccWindow() == qcomGccWindow(), "the window is a singleton");

    /* Dropping the override puts the real mapping path back. There is no kernel mapper on the
       host, so the next map attempt fails -- which is the honest answer, and proves the module
       does not silently keep using a window it was told to forget. */
    Check(qcomClkBindHostWindow(nullptr) != FALSE, "override cleared");
    Check(qcomGccWindow() == nullptr, "with no mapper and no override there is no window");
    Check(qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_PCIE0_ALL, nullptr) ==
              FALSE,
          "and a vote without a window fails instead of writing somewhere else");

    /* Re-bind for the remaining sections. */
    GccReset();
}

} /* namespace */

int main()
{
    std::printf("clk: package/soc/Qcom/clk host tests\n");

    TableFacts();
    VoteTests();
    BranchPredicate();
    BranchEnableWindow();
    BranchEnableIo();
    GdscTests();
    WindowTests();

    if (gFailures != 0u) {
        std::printf("clk: %u checks, %u FAILED\n", gChecks, gFailures);
        return 1;
    }
    std::printf("clk: %u checks, 0 failures\n", gChecks);
    return 0;
}
