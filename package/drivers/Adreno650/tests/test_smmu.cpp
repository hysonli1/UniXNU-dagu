/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SMMU / page-table domain: context-bank split, per-process address spaces, page-table pool,
 * 2 MiB blocks and empty-L3 reclaim.
 *
 * Split out of the former tests/gpu_host_tests.cpp (Phase 3, pure structure move);
 * every case and assertion is unchanged.
 */
#include "test_common.h"

/* Register field masks for the SMMU and stage-2 assertions below. The values come
 * from the vendor arm-smmu-regs.h
 * (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/iommu/arm-smmu-regs.h) and the ARM
 * VMSA VTCR layout: the tests pin the fields the driver owns and stay silent on
 * reserved/handoff bits, so an encoding detail cannot masquerade as a contract. */
namespace smmu_field {
constexpr UINT32 kSAcrCacheLock = 1u << 26;

constexpr UINT32 kScr0ClientPd = 1u << 0;
constexpr UINT32 kScr0Gfre = 1u << 1;
constexpr UINT32 kScr0Gfie = 1u << 2;
constexpr UINT32 kScr0GcfgFre = 1u << 4;
constexpr UINT32 kScr0GcfgFie = 1u << 5;
constexpr UINT32 kScr0BsuMask = 3u << 14;

constexpr UINT32 kSmrValid = 1u << 31;
constexpr UINT32 kSmrMaskShift = 16;
constexpr UINT32 kSmrMaskMask = 0x7fffu;
constexpr UINT32 kSmrIdMask = 0x7fffu;

constexpr UINT32 kS2crCbndxShift = 0;
constexpr UINT32 kS2crCbndxMask = 0xffu;
constexpr UINT32 kS2crTypeShift = 16;
constexpr UINT32 kS2crTypeMask = 0x3u;
constexpr UINT32 kS2crTypeTrans = 0u;
constexpr UINT32 kS2crTypeFault = 2u;


constexpr UINT32 kSctlrM = 1u << 0;
constexpr UINT32 kSctlrTre = 1u << 1;
constexpr UINT32 kSctlrAfe = 1u << 2;
constexpr UINT32 kSctlrCfre = 1u << 5;
constexpr UINT32 kSctlrCfie = 1u << 6;
constexpr UINT32 kSctlrCfcfg = 1u << 7;

/* ARM VMSA VTCR: T0SZ[5:0], SL0[7:6], IRGN0[9:8], ORGN0[11:10], SH0[13:12],
 * TG0[15:14] (0 = 4K), PS[18:16], RES1[31]. */
constexpr UINT32 kVtcrRes1 = 1u << 31;
constexpr UINT32 kVtcrT0szMask = 0x3fu;
constexpr UINT32 kVtcrSl0Shift = 6;
constexpr UINT32 kVtcrSl0Mask = 0x3u;
constexpr UINT32 kVtcrIrgn0Shift = 8;
constexpr UINT32 kVtcrIrgn0Mask = 0x3u;
constexpr UINT32 kVtcrOrgn0Shift = 10;
constexpr UINT32 kVtcrOrgn0Mask = 0x3u;
constexpr UINT32 kVtcrSh0Shift = 12;
constexpr UINT32 kVtcrSh0Mask = 0x3u;
constexpr UINT32 kVtcrTg0Shift = 14;
constexpr UINT32 kVtcrTg0Mask = 0x3u;
constexpr UINT32 kVtcrTg0_4k = 0u;
constexpr UINT32 kVtcrPsShift = 16;
constexpr UINT32 kVtcrPsMask = 0x7u;
} // namespace smmu_field
using namespace smmu_field;

static VOID A650SmmuStaticStart()
{
    GpuPlatformData data = MockData();
    data.bytes[(UINT32)Window::Smmu] = 0x10000;
    A650Io io(FakeMap, nullptr);
    Check(io.Map(data) == Result::Ok, "smmu io map");
    const UINT32 kSmr0Handoff = 0xdeadbeefu;
    /* ID0 = 0x4c017e06 是这块板读回的真实值（NUMSMRG = 6，无 EXIDS）；
     * ID2 = 0（IAS = OAS = 32 bit）：VTCR 必须从 ID 寄存器推导，不能写死。 */
    io.Write(Window::Smmu, 0x20, 0x4c017e06u);
    io.Write(Window::Smmu, 0x10, kSAcrCacheLock | 0x1u);   /* sACR with CACHE_LOCK */
    io.Write(Window::Smmu, 0x00, 0xffffffffu);             /* sCR0 all ones */
    io.Write(Window::Smmu, 0x800, kSmr0Handoff);           /* SMR0 handoff value */
    io.Write(Window::Smmu, 0x810, 0xdeadbeefu);            /* SMR4 handoff value */

    A650Smmu smmu(io, data);
    Check(smmu.Probe(data) == Result::Ok, "smmu probe");
    Check(smmu.Start() == Result::Ok, "smmu start");

    /* Start() contract: unlock the stream table, then program the global
     * configuration. Only the fields the driver owns are pinned. */
    Check((io.Read(Window::Smmu, 0x10) & kSAcrCacheLock) == 0, "sACR cache lock cleared");
    const UINT32 scr0 = io.Read(Window::Smmu, 0x00);
    Check((scr0 & kScr0ClientPd) == 0, "sCR0 clientpd cleared");
    const UINT32 faultIrqs = kScr0Gfre | kScr0Gfie | kScr0GcfgFre | kScr0GcfgFie;
    Check((scr0 & faultIrqs) == faultIrqs, "sCR0 fault irqs enabled");
    Check((scr0 & kScr0BsuMask) == 0, "sCR0 BSU cleared");
    Check(io.Read(Window::Smmu, 0x800) == kSmr0Handoff, "handoff SMR untouched before InitContext");

    Check(smmu.Map(0x60001000ull, 0x100000ull, 0x1000) == Result::Ok, "smmu map");
    Check(smmu.InitContext() == Result::Ok, "smmu init context");

    /* SMR/S2CR 契约（v115：4 条**带 mask** 的路由，对照 vendor DT 的
     * <&kgsl_smmu id mask>）：
     *   {0,0x401} → 0/1/0x400/0x401（gfx3d_user + TBU1 变体）
     *   {2,0x400} → 2/0x402（旧 6 条精确匹配里漏掉的一条）
     *   {4,0x400} → 4/0x404、{5,0x400} → 5/0x405（GMU；未拆分时回退 CB0）
     * MASK 位 0x400 是 TBU1 选择位，硬件匹配时忽略它（SMR = id | mask<<16），所以
     * 一条条目同时覆盖 TBU0 与 TBU1。S2CR 不能写 TYPE=BYPASS：本 SoC 家族固件上
     * BYPASS 读回也是 FAULT。 */
    const UINT32 routeIds[4] = {0u, 2u, 4u, 5u};
    const UINT32 routeMasks[4] = {0x401u, 0x400u, 0x400u, 0x400u};
    for (UINT32 i = 0; i < 4; i++) {
        const UINT32 smr = io.Read(Window::Smmu, 0x800 + i * 4);
        const UINT32 s2cr = io.Read(Window::Smmu, 0xc00 + i * 4);
        Check((smr & kSmrValid) != 0, "GMU SMR valid");
        Check((smr & kSmrIdMask) == routeIds[i], "SMR carries the vendor DT stream ID");
        Check(((smr >> kSmrMaskShift) & kSmrMaskMask) == routeMasks[i],
              "SMR carries the vendor DT mask (0x401 / 0x400)");
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeTrans, "stream uses TRANS");
        Check(((s2cr >> kS2crCbndxShift) & kS2crCbndxMask) == 0, "stream uses CB0 (no split)");
    }
    /* 这颗 SMMU 有 6 个 SMR 槽，v115 只用掉 4 条：剩下两个必须保持"不匹配 + FAULT"，
     * 否则未匹配的流会落进某个地址空间。 */
    for (UINT32 idx = 4; idx < 6; idx++) {
        Check((io.Read(Window::Smmu, 0x800 + idx * 4) & kSmrValid) == 0, "unused SMR slot is invalid");
        const UINT32 s2cr = io.Read(Window::Smmu, 0xc00 + idx * 4);
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeFault, "unused S2CR is FAULT");
    }

    /* 这台 SMMU 是 S1-only（ID0.S2TS=0、ID1.NUMS2CB=0），CBAR.Type 必须是
     * 1 = S1_TRANS_S2_BYPASS，值 0x1f300（与 ArmSmmu4K kit 编码一致）。 */
    const UINT32 cbar = io.Read(Window::Smmu, 0x1000);
    Check(((cbar >> 16) & 0x3u) == 1u, "CBAR0 Type = S1_TRANS_S2_BYPASS");
    Check((cbar & 0x3fu) == 0u, "CBAR0 CBNDX = 0");
    Check((io.Read(Window::Smmu, 0x1800) & 1u) == 1u, "CBA2R AArch64");
    /* stage-1 TCR：4K 粒、T0SZ=32、SH0=outer、IRGN0/ORGN0=NC、EPD1=1。 */
    Check(io.Read(Window::Smmu, 0x8030) == 0x80802020u, "CB0 TCR is stage-1 4K/32-bit/NC");
    Check(io.Read(Window::Smmu, 0x8010) == 0x00038011u, "CB0 TCR2 PS/flags");
    Check(io.Read(Window::Smmu, 0x8038) == 0x0000ff44u, "CB0 MAIR0 attr0 = Normal NC");
    const UINT64 ttbr0 = ((UINT64)io.Read(Window::Smmu, 0x8024) << 32) | io.Read(Window::Smmu, 0x8020);
    /* GAP-22 Phase 2：CB0 的 ASID 是 **2**（不是 1）—— ASID 必须跨 bank 全局唯一，
     * 因为 CB1（GMU）固定用 1，而 SCTLR.ASIDPNE 在本机硬件上读回 0。 */
    Check((ttbr0 >> 48) == 2ull, "CB0 TTBR0 carries ASID 2 (CB1 keeps 1)");
    Check((ttbr0 & 0xfffu) == 0u, "CB0 TTBR0 root is 4K aligned");
    const UINT32 sctlr = io.Read(Window::Smmu, 0x8000);
    Check((sctlr & kSctlrM) != 0, "CB0 SCTLR.M set");
    /* GMU 的 context bank 必须是 no-stall：kgsl_gmu.c:298-304 明确
     * "Disable stall on fault for the GMU context bank. This sets SCTLR.CFCFG = 0."
     * CFCFG=1 会让翻译失败停住访问，没有 fault handler 时表现为总线挂死。 */
    Check((sctlr & kSctlrCfcfg) == 0, "CB0 SCTLR CFCFG clear (no-stall)");
    Check((sctlr & (kSctlrCfie | kSctlrCfre)) == (kSctlrCfie | kSctlrCfre),
          "CB0 SCTLR CFIE/CFRE set");
    Check((sctlr & (kSctlrAfe | kSctlrTre)) == (kSctlrAfe | kSctlrTre), "CB0 SCTLR AFE/TRE");
    /* stage-1 需要的 HUPCF/ASIDPNE，与 kit 的 0x1167 一致。 */
    Check((sctlr & (1u << 12)) != 0, "CB0 SCTLR ASIDPNE set");
}

static VOID A650PageTableContract()
{
    A650SmmuPageTable pt;

    /* No mapping before the root table exists. */
    Check(pt.Map(0x60001000ull, 0x100000ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "map before alloc rejected");
    Check(pt.Alloc() == Result::Ok, "page table alloc");
    Check(pt.Alloc() == Result::Ok, "alloc is idempotent");

    const UINT64 root_pa = pt.RootPa();
    Check(root_pa != 0 && (root_pa & 0xfffull) == 0, "root PA recorded and page aligned");

    /* A mapper accepts page-aligned runs and rejects what it cannot encode. */
    Check(pt.Map(0x60001000ull, 0x100000ull, 0x2000, A650SmmuPageTable::kLeafPriv) == Result::Ok, "map two pages");
    Check(pt.Map(0x60001800ull, 0x100000ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "unaligned iova rejected");
    Check(pt.Map(0x60001000ull, 0x100001ull, 0x1000, A650SmmuPageTable::kLeafPriv) == Result::Argument, "unaligned pa rejected");
    Check(pt.Map(0x60001000ull, 0x100000ull, 0, A650SmmuPageTable::kLeafPriv) == Result::Argument, "empty range rejected");

    /* 叶子权限位契约：默认映射用 AP=0b00（EL1 专属），显式请求时用 AP[1]=1。
     * GMU 侧一直用前者且真机可工作；CP 取指可能需要后者，两者不能混为一谈。 */
    Check(A650SmmuPageTable::kLeafPriv == 0xE03ull, "privileged leaf bits are 0xE03");
    Check(A650SmmuPageTable::kLeafUnpriv == 0xE43ull, "unprivileged leaf bits are 0xE43");
    Check((A650SmmuPageTable::kLeafPriv & ~A650SmmuPageTable::kLeafUnpriv) == 0,
          "unpriv leaf differs only by AP[1](bit6)");
    Check((A650SmmuPageTable::kLeafUnpriv & 0x40ull) != 0, "unpriv leaf sets AP[1]");

    /* ---- GAP-10：LeafUnprivFor(writeback, shareability) 契约 ----
     * 硬件口径：MAIR0 = 0x0000ff44（小端）⇒ Attr0 = 0x44 Normal NC、Attr1 = 0xFF
     * Normal WB-RWA。叶子 [4:2]=AttrIndx、[9:8]=SH。
     *   (0, 2) = valid|AP[1]|AF|nG|AttrIndx0|SH=outer = 0xE43（= 旧 kLeafUnpriv，逐位回归）
     *   (1, 3) = 同上但 AttrIndx1|SH=inner      = 0xF47
     * 这两条锁住“wb/share 真的编码进叶子”，也锁住 MAIR 字节序没被写反。 */
    Check(A650SmmuPageTable::LeafUnprivFor(0, 2) == 0xE43ull,
          "LeafUnprivFor(0,2) == 0xE43 (Normal NC + outer shareable)");
    Check(A650SmmuPageTable::LeafUnprivFor(1, 3) == 0xF47ull,
          "LeafUnprivFor(1,3) == 0xF47 (Normal WB-RWA + inner shareable)");
    Check(A650SmmuPageTable::LeafUnprivFor(0, 2) == A650SmmuPageTable::kLeafUnpriv,
          "LeafUnprivFor(0,2) is bit-identical to the pre-GAP-10 kLeafUnpriv");
    Check(A650SmmuPageTable::LeafUnprivFor(1, 2) == 0xE47ull,
          "LeafUnprivFor(1,2) sets AttrIndx=1 only");
    Check(((A650SmmuPageTable::LeafUnprivFor(1, 3) >> 2) & 0x7ull) == 1ull,
          "writeback=1 selects MAIR attr1 (AttrIndx=1)");
    Check(((A650SmmuPageTable::LeafUnprivFor(0, 3) >> 2) & 0x7ull) == 0ull,
          "writeback=0 selects MAIR attr0 (AttrIndx=0)");
    Check(((A650SmmuPageTable::LeafUnprivFor(1, 3) >> 8) & 0x3ull) == 3ull,
          "SH[9:8] carries shareability");
    /* 两个叶子只在 AttrIndx / SH 上不同：不能顺手改动 AP/AF/nG（那会改变访问权限）。 */
    const UINT64 maskOther = ~((0x7ull << 2) | (0x3ull << 8));
    Check((A650SmmuPageTable::LeafUnprivFor(0, 2) & maskOther) ==
              (A650SmmuPageTable::LeafUnprivFor(1, 3) & maskOther),
          "wb/share only touch AttrIndx and SH bits");

    /* Contract: a mapped iova's L1 slot holds a valid table descriptor and an
     * iova that was never mapped leaves its slot empty. (Deeper levels are not
     * reachable through the product API, so the mapped PA itself cannot be
     * asserted here; see the report's gap note about Lookup().) */
    UINT64 *root = pt.Root();
    Check(root != nullptr, "root table exposed");
    Check((root[(0x60001000ull >> 30) & 0x1ff] & 3ull) == 3ull,
          "mapped iova has a valid L1 table descriptor");
    Check(root[(0x20000000ull >> 30) & 0x1ff] == 0, "unmapped L1 slot stays empty");

    /* Remapping an already-mapped range must update it, not fail. */
    Check(pt.Map(0x60001000ull, 0x200000ull, 0x2000, A650SmmuPageTable::kLeafPriv) == Result::Ok, "remap same range");

    pt.Free();
    Check(pt.Root() == nullptr && pt.RootPa() == 0, "free releases the root table");
}

/* VTCR is decoded by the hardware field by field: assert that the encoder
 * derives every field from the ID2 nibbles and keeps a 4K, 3-level, WBWA-walk
 * stage 2, instead of pinning a whole-register constant. */
static VOID CheckVtcr(UINT32 id2, UINT32 ias, UINT32 ps, const CHAR8 *what)
{
    const UINT32 vtcr = A650Smmu::VtcrFromId2(id2);
    Check((vtcr & kVtcrRes1) != 0, what);
    Check((vtcr & kVtcrT0szMask) == (64u - ias), what);
    Check(((vtcr >> kVtcrSl0Shift) & kVtcrSl0Mask) == 1u, what);
    Check(((vtcr >> kVtcrTg0Shift) & kVtcrTg0Mask) == kVtcrTg0_4k, what);
    Check(((vtcr >> kVtcrPsShift) & kVtcrPsMask) == ps, what);
    Check(((vtcr >> kVtcrSh0Shift) & kVtcrSh0Mask) == 3u, what);
    Check(((vtcr >> kVtcrIrgn0Shift) & kVtcrIrgn0Mask) == 1u, what);
    Check(((vtcr >> kVtcrOrgn0Shift) & kVtcrOrgn0Mask) == 1u, what);
}

static VOID VtcrEncoding()
{
    /* ID2[3:0] = IAS, ID2[7:4] = OAS; PS 0 = 32, 1 = 36, 2 = 40, 3 = 42. */
    CheckVtcr(0x22, 40, 2, "VTCR 40/40-bit");
    CheckVtcr(0x00, 32, 0, "VTCR 32/32-bit");
    CheckVtcr(0x11, 36, 1, "VTCR 36/36-bit");
    CheckVtcr(0x33, 42, 3, "VTCR 42/42-bit");
    /* Reserved size codes have no legal VTCR. */
    Check(A650Smmu::VtcrFromId2(0xff) == 0, "reserved IAS has no VTCR");
    Check(A650Smmu::VtcrFromId2(0x2f) == 0, "reserved OAS has no VTCR");
}

/* ID/全局寄存器的“上电后”快照：sACR 带 CACHE_LOCK、sCR0 全 1、SMR 有 handoff 值。 */
static VOID SmmuPresetIdleState(MockRegIo &io)
{
    io.Preset(Window::Smmu, kSmmuId0, kSplitId0);
    io.Preset(Window::Smmu, kSmmuId1, kSplitId1);
    io.Preset(Window::Smmu, kSmmuId2, 0u);
    io.Preset(Window::Smmu, kSmmuSAcr, kSmmuAcrCacheLock | 0x1u);
    io.Preset(Window::Smmu, kSmmuSCr0, 0xffffffffu);
    io.Preset(Window::Smmu, kSmmuSmrBase, 0xdeadbeefu);
}

static UINT64 SmmuReadTtbr0(MockRegIo &io, UINT32 bank)
{
    const UINT32 cb = SmmuCbOffset(bank);
    return ((UINT64)io.Value(Window::Smmu, cb + kCbTtbr0Hi) << 32) |
           (UINT64)io.Value(Window::Smmu, cb + kCbTtbr0Lo);
}

static UINT32 SmmuS2crCbndx(MockRegIo &io, UINT32 index)
{
    return io.Value(Window::Smmu, kSmmuS2crBase + index * 4) & 0xffu;
}

/* 1) 双 CB 的 S2CR 路由 + 两个地址空间互不可见。 */
static VOID A650SmmuSplitRouting()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);

    Check(smmu.Start() == Result::Ok, "split: smmu start");
    Check(smmu.IsSplitCb(), "split: cb1 probe enables the dual context banks");
    Check(smmu.AsidBits() == 16u, "split: probe reports a 16-bit ASID");
    Check(smmu.InitContext() == Result::Ok, "split: init context");

    /* 路由（v115：4 条带 mask 的条目，索引 = 条目序号而不是 stream ID）：
     *   SMR[0]={0,0x401} → CB0、SMR[1]={2,0x400} → CB0（GPU/CP）
     *   SMR[2]={4,0x400} → CB1、SMR[3]={5,0x400} → CB1（GMU）
     * SMR[4..5] 保持"不匹配 + FAULT"。 */
    for (UINT32 i = 0; i < 2u; i++) {
        Check(SmmuS2crCbndx(io, i) == 0u, "split: GPU/CP streams route to CB0");
    }
    for (UINT32 i = 2u; i < 4u; i++) {
        Check(SmmuS2crCbndx(io, i) == 1u, "split: GMU streams route to CB1");
    }
    for (UINT32 i = 4u; i < 6u; i++) {
        Check(io.Value(Window::Smmu, kSmmuSmrBase + i * 4) == 0u,
              "split: unused SMR slot stays invalid");
        const UINT32 s2cr = io.Value(Window::Smmu, kSmmuS2crBase + i * 4);
        Check(((s2cr >> kS2crTypeShift) & kS2crTypeMask) == kS2crTypeFault,
              "split: unused S2CR stays FAULT");
    }

    Check(smmu.MapVm(kGmuVm, 0x4000ull, 0x200000ull, 0x4000) == Result::Ok,
          "split: map the GMU icache window in the GMU address space");
    Check(smmu.MapVm(kGmuVm, 0x60000000ull, 0x300000ull, 0x4000) == Result::Ok,
          "split: map the GMU dummy page in the GMU address space");
    UINT64 gmu_leaf = 0, kernel_leaf = 0;
    Check(smmu.DescribeVm(kGmuVm, 0x4000ull, &gmu_leaf) == Result::Ok && gmu_leaf != 0,
          "split: the GMU mapping is visible through the GMU address space");
    Check(smmu.DescribeVm(kKernelVm, 0x4000ull, &kernel_leaf) == Result::Ok && kernel_leaf == 0,
          "split: the GMU mapping is invisible to the kernel address space");
    Check(smmu.VmTtbr0ForTest(kGmuVm) != smmu.VmTtbr0ForTest(kKernelVm),
          "split: the two banks use different root tables");
    smmu.Stop();
}

/* 2) CB1 的完整编程序列（与 CB0 逐字段同构，但根表/ASID 来自 gmu_vm_）。 */
static VOID A650SmmuCb1Programming()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);

    Check(smmu.Start() == Result::Ok && smmu.IsSplitCb(), "cb1 prog: split is active");
    Check(smmu.InitContext() == Result::Ok, "cb1 prog: init context");

    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    Check(io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)) == kCbarStage1Bypass,
          "cb1 prog: CBAR1 = 0x1f300 (stage-1 translate, stage-2 bypass)");
    Check(io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)) == kCba2rVa64,
          "cb1 prog: CBA2R1 = 1 (AArch64)");
    Check(io.Value(Window::Smmu, cb1 + kCbTcr2) == kTcr2Asid16Ps36,
          "cb1 prog: CB1.TCR2 = 0x38011");
    Check(io.Value(Window::Smmu, cb1 + kCbTcr) == kTcrStage1Va32,
          "cb1 prog: CB1.TCR = 0x80802020");
    Check(io.Value(Window::Smmu, cb1 + kCbMair0) == kMair0NcWb,
          "cb1 prog: CB1.MAIR0 = 0xff44");
    Check(io.Value(Window::Smmu, cb1 + kCbSctlr) == kSctlrStage1Enable,
          "cb1 prog: CB1.SCTLR = 0x1167");
    Check((io.Value(Window::Smmu, cb1 + kCbActlr) & kCbActlrCpre) == 0u,
          "cb1 prog: CB1.ACTLR.CPRE is cleared");

    const UINT64 ttbr0 = SmmuReadTtbr0(io, kSmmuCbGmu);
    Check(ttbr0 != 0 && (ttbr0 & 0xfffull) == 0,
          "cb1 prog: CB1.TTBR0 points at a 4K-aligned root table");
    Check((ttbr0 >> 48) == 1ull, "cb1 prog: CB1.TTBR0 carries ASID 1");
    Check(ttbr0 == smmu.VmTtbr0ForTest(kGmuVm),
          "cb1 prog: CB1.TTBR0 is gmu_vm_'s ASID<<48|RootPa");
    smmu.Stop();
}

/* 3) 探针失败 → fail-closed 单 CB0：绝不写任何 cbndx=1 路由。 */
static VOID A650SmmuCb1ProbeFailClosed()
{
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    for (UINT32 mode = 0; mode < 2u; mode++) {
        MockRegIo io;
        SmmuPresetIdleState(io);
        if (mode == 0u) {
            /* CBAR(1) 读回 0：CB1 的寄存器块根本不存在/被固件锁住。 */
            io.Override(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu), 0u);
        } else {
            /* TTBR0 读回 0：CB1 存在但页表基址寄存器不可写。 */
            io.Override(Window::Smmu, cb1 + kCbTtbr0Lo, 0u);
            io.Override(Window::Smmu, cb1 + kCbTtbr0Hi, 0u);
        }
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);

        Check(smmu.ProbeCb1AndAsid() == Result::SmmuFailed,
              "fail-closed: the probe reports SmmuFailed on a dead CB1");
        Check(smmu.AsidBits() == 0u, "fail-closed: no ASID width claimed after a failed probe");
        Check(smmu.Start() == Result::Ok, "fail-closed: start still succeeds on single CB0");
        Check(!smmu.IsSplitCb(), "fail-closed: IsSplitCb() is false");
        Check(smmu.InitContext() == Result::Ok, "fail-closed: init context on CB0");
        for (UINT32 i = 0; i < 6u; i++) {
            Check(SmmuS2crCbndx(io, i) == 0u,
                  "fail-closed: every stream stays on CB0, zero cbndx=1 residue");
        }
        Check(smmu.MapVm(kGmuVm, 0x4000ull, 0x200000ull, 0x4000) == Result::Ok,
              "fail-closed: the GMU map still succeeds");
        UINT64 leaf = 0;
        Check(smmu.DescribeVm(kKernelVm, 0x4000ull, &leaf) == Result::Ok && leaf != 0,
              "fail-closed: the GMU mapping falls back into the kernel VM (CB0)");
        Check(smmu.VmTtbr0ForTest(kGmuVm) == smmu.VmTtbr0ForTest(kKernelVm),
              "fail-closed: kGmuVm resolves to the kernel VM");
        smmu.Stop();
    }
}

/* 4) ASID 位宽探测：原样回读 = 16 bit；只保留低 8 位 = 8 bit。 */
static VOID A650SmmuAsidWidthProbe()
{
    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.ProbeCb1ForTest() == Result::Ok, "asid: probe ok with a full readback");
        Check(smmu.AsidBits() == 16u, "asid: full 0x1234 readback means 16-bit ASID");
    }
    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
        io.Override(Window::Smmu, cb1 + kCbTtbr0Lo, (UINT32)0x12345000ull);
        /* 8-bit ASID 的回读形状：0x0034_1234_5000（ASID[15:8] 丢掉了，PA 保留）。 */
        io.Override(Window::Smmu, cb1 + kCbTtbr0Hi, 0x00340000u);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.ProbeCb1ForTest() == Result::Ok, "asid: probe ok with a truncated readback");
        Check(smmu.AsidBits() == 8u, "asid: 0x0034 readback means 8-bit ASID");
    }
}

/* 5) Stop() 在 split 模式下同时关两个 bank。 */
static VOID A650SmmuStopBothBanks()
{
    MockRegIo io;
    SmmuPresetIdleState(io);
    GpuPlatformData data = SmmuTestData();
    A650Smmu smmu(io, data);
    Check(smmu.Start() == Result::Ok && smmu.InitContext() == Result::Ok,
          "stop: smmu up with split active");
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    Check(io.Value(Window::Smmu, cb0 + kCbSctlr) == kSctlrStage1Enable &&
              io.Value(Window::Smmu, cb1 + kCbSctlr) == kSctlrStage1Enable,
          "stop: both banks are translating before Stop()");
    smmu.Stop();
    Check(io.Value(Window::Smmu, cb0 + kCbSctlr) == 0u, "stop: CB0.SCTLR = 0");
    Check(io.Value(Window::Smmu, cb1 + kCbSctlr) == 0u, "stop: CB1.SCTLR = 0");
}

/* 6) A650PtPool：跨 chunk、乱序释放、chunk 回收、耗尽。 */
static VOID A650PtPoolChunks()
{
    A650PtPool pool;
    pool.SetMaxChunks(2);
    static PtTable tables[A650PtPool::kTablesPerChunk * 2u];
    for (UINT32 i = 0; i < A650PtPool::kTablesPerChunk * 2u; i++) {
        Check(pool.AllocTable(&tables[i]) == Result::Ok, "pt pool: table allocation across 2 chunks");
        Check(tables[i].virt != nullptr && (tables[i].pa & 0xfffull) == 0,
              "pt pool: every table is 4K aligned and backed");
    }
    Check(pool.ChunkCount() == 2u, "pt pool: 128 tables span exactly 2 chunks");
    Check(pool.UsedTables() == 128u, "pt pool: 128 tables recorded as used");
    PtTable extra{};
    Check(pool.AllocTable(&extra) == Result::MemoryFailed, "pt pool: the 129th table is refused");

    /* 乱序（步长 37 与 64 互质 → 正好是一个置换）释放第二块 chunk 的全部表：
     * 位图清位必须与释放顺序无关，最后一张落下时整块 chunk 立即回收。 */
    for (UINT32 k = 0; k < A650PtPool::kTablesPerChunk; k++) {
        const UINT32 idx = A650PtPool::kTablesPerChunk +
                           ((k * 37u) % A650PtPool::kTablesPerChunk);
        Check(pool.FreeTable(tables[idx]) == Result::Ok, "pt pool: out-of-order free accepted");
    }
    Check(pool.ChunkCount() == 1u, "pt pool: the fully free chunk is reclaimed");
    Check(pool.UsedTables() == 64u, "pt pool: used count follows the reclaimed chunk");
    Check(pool.AllocTable(&extra) == Result::Ok, "pt pool: allocation succeeds after reclaim");

    for (UINT32 i = 0; i < A650PtPool::kTablesPerChunk; i++) {
        Check(pool.FreeTable(tables[i]) == Result::Ok, "pt pool: first chunk released");
    }
    Check(pool.FreeTable(extra) == Result::Ok, "pt pool: last table released");
    Check(pool.UsedTables() == 0u, "pt pool: UsedTables() is 0 after a full release");
    Check(pool.ChunkCount() == 1u, "pt pool: one hot chunk is retained (no thrash)");
    Check(pool.PeakTables() == 128u, "pt pool: PeakTables() tracks the high-water mark");
}

/* 7) 页表按需建表：32 MiB 恰好 1 根 + 1 L2 + 16 L3 = 18 张。 */
static VOID A650SmmuPageTableOnDemand()
{
    A650PtPool pool;
    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "on-demand: root table allocated");
    Check(pool.UsedTables() == 1u, "on-demand: an empty page table costs exactly one table");
    Check(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(32u << 20),
                 A650SmmuPageTable::kLeafPriv) == Result::Ok,
          "on-demand: map 32 MiB");
    Check(pool.UsedTables() == 18u, "on-demand: 32 MiB needs 1 root + 1 L2 + 16 L3 = 18 tables");
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    Check(pt.Describe(0x80000000ull + (15ull << 21), &l1, &l2, &l3) == Result::Ok && l3 != 0,
          "on-demand: the last mapped 2 MiB block has a leaf");
    pt.Free();
    Check(pool.UsedTables() == 0u, "on-demand: every table goes back to the pool on Free()");
    Check(pt.Root() == nullptr && pt.RootPa() == 0, "on-demand: root is released");
}

/* 8) Map() 半途池耗尽：一个叶子都不许落盘（两遍写法）。 */
static VOID A650SmmuPageTableMidMapExhaustion()
{
    A650PtPool pool;
    pool.SetMaxChunks(1);   /* 64 张表 */
    static PtTable ballast[54];
    for (UINT32 i = 0; i < 54u; i++) {
        Check(pool.AllocTable(&ballast[i]) == Result::Ok, "mid-map: ballast allocation");
    }
    Check(pool.UsedTables() == 54u, "mid-map: 10 tables left in the pool");

    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "mid-map: root table allocated");
    /* 18 MiB = 9 个 2 MiB 块：需要 1 L2 + 9 L3，但只剩 9 张表 → 第 9 张 L3 失败。 */
    Check(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(18u << 20),
                 A650SmmuPageTable::kLeafPriv) == Result::MemoryFailed,
          "mid-map: exhausting the pool makes Map() fail");
    for (UINT32 i = 0; i < 8u; i++) {
        UINT64 l1 = 0, l2 = 0, l3 = 1;
        Check(pt.Describe(0x80000000ull + ((UINT64)i << 21), &l1, &l2, &l3) == Result::Ok &&
                  l3 == 0,
              "mid-map: no half-written leaf survives the failure (zero PTE leak)");
    }
    {
        UINT64 l1 = 0, l2 = 0, l3 = 1;
        Check(pt.Describe(0x80000000ull + (8ull << 21), &l1, &l2, &l3) == Result::Ok && l3 == 0,
              "mid-map: the block whose L3 could not be built has no leaf either");
    }
    pt.Free();
    for (UINT32 i = 0; i < 54u; i++) {
        Check(pool.FreeTable(ballast[i]) == Result::Ok, "mid-map: ballast released");
    }
    Check(pool.UsedTables() == 0u, "mid-map: the pool is fully returned");
}

/* 9) 真机隔离验收 VerifyCb0Ttbr0Switch() + 双 bank 故障打印。 */
static VOID A650SmmuLiveVerifyAndFaultDump()
{
    /* 寄存器偏移契约（双 CB 拆分后每处都可能是 0x8xxx 或 0x9xxx，钉死数值）：
     * CB1 = 0x9000，故障窗口 = 0x9058/0x9060/0x9064/0x9068。 */
    Check(SmmuCbOffset(kSmmuCbGmu) == 0x9000u && kCbFsr == 0x58u && kCbFarLo == 0x60u &&
              kCbFarHi == 0x64u && kCbFsynr0 == 0x68u,
          "regs: CB1 fault window is 0x9058/0x9060/0x9064/0x9068");

    {
        MockRegIo io;
        SmmuPresetIdleState(io);
        GpuPlatformData data = SmmuTestData();
        A650Smmu smmu(io, data);
        Check(smmu.Start() == Result::Ok && smmu.InitContext() == Result::Ok,
              "live-verify: smmu up with split active");
        Check(smmu.Map(0x2000000ull, 0x400000ull, 0x1000) == Result::Ok,
              "live-verify: map the CP SQE block on CB0");

        const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
        const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
        /* CBn_FSR 是 W1C：真实硬件上 ProgramBank 的“写 0xffffffff 清粘滞位”之后
         * 读回是 0。mock 只是普通寄存器文件，这里手动把两个 bank 的 FSR 归零，
         * 让后面 CB1 无故障的断言与真机语义一致。 */
        io.Preset(Window::Smmu, cb0 + kCbFsr, 0u);
        io.Preset(Window::Smmu, cb1 + kCbFsr, 0u);
        const UINT64 asid1 = smmu.VmTtbr0ForTest(kKernelVm);
        const UINT64 root_pa = asid1 & 0xffffffffffffull;
        /* GAP-22 Phase 2：kernel_vm_ 的 ASID 是 2，探针用的是"既不是 1（CB1）也不是
         * 2（CB0 常态）"的 3 —— 2→3→2 才是一次真正的往返切换。 */
        const UINT64 asid2 = (3ull << 48) | root_pa;
        const UINT32 cb1_snapshot[6] = {
            io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)),
            io.Value(Window::Smmu, cb1 + kCbTcr2),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Lo),
            io.Value(Window::Smmu, cb1 + kCbTtbr0Hi),
            io.Value(Window::Smmu, cb1 + kCbSctlr),
        };

        Check(smmu.VerifyCb0Ttbr0Switch() == Result::Ok,
              "live-verify: cb0 ttbr0 ASID 2->3->2 round trip succeeds");
        Check(io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid2) &&
                  io.WasWritten(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid2 >> 32)),
              "live-verify: ASID 3 (probe, != CB0's 2 and != CB1's 1) was really written into CB0.TTBR0");
        Check(SmmuReadTtbr0(io, kSmmuCbGpu) == asid1,
              "live-verify: CB0.TTBR0 is restored to ASID 2");
        Check(io.Value(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)) == cb1_snapshot[0] &&
                  io.Value(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)) == cb1_snapshot[1] &&
                  io.Value(Window::Smmu, cb1 + kCbTcr2) == cb1_snapshot[2] &&
                  io.Value(Window::Smmu, cb1 + kCbTtbr0Lo) == cb1_snapshot[3] &&
                  io.Value(Window::Smmu, cb1 + kCbTtbr0Hi) == cb1_snapshot[4] &&
                  io.Value(Window::Smmu, cb1 + kCbSctlr) == cb1_snapshot[5],
              "live-verify: switching CB0 leaves every CB1 register untouched");
        smmu.Stop();
    }

    /* 故障打印：干净的映像读两个 bank 但都不报错。 */
    {
        MockRegIo io;
        Check(!DumpSmmuFaultAll(io), "fault-dump: a clean SMMU reports no fault");
        Check(io.WasRead(Window::Smmu, 0x8058u) && io.WasRead(Window::Smmu, 0x8060u) &&
                  io.WasRead(Window::Smmu, 0x8064u) && io.WasRead(Window::Smmu, 0x8068u),
              "fault-dump: CB0's FSR/FAR/FSYNR0 are read");
        Check(io.WasRead(Window::Smmu, 0x9058u) && io.WasRead(Window::Smmu, 0x9060u) &&
                  io.WasRead(Window::Smmu, 0x9064u) && io.WasRead(Window::Smmu, 0x9068u),
              "fault-dump: CB1's FSR/FAR_LO/FAR_HI/FSYNR0 are read too");
    }
    /* CB1 故障必须被认出来：只读 CB0 的旧实现会把它报成 “smmu clean”。 */
    {
        MockRegIo io;
        io.Preset(Window::Smmu, 0x9058u, 0x3u);              /* TF | AFF */
        io.Preset(Window::Smmu, 0x9060u, 0xdeadb000u);
        io.Preset(Window::Smmu, 0x9064u, 0x1u);              /* FAR = 0x1deadb000 */
        io.Preset(Window::Smmu, 0x9068u, 0x40u);             /* IND（取指） */
        Check(DumpSmmuFaultAll(io), "fault-dump: a CB1 fault is reported");
    }
    /* CB0 故障同样要被认出来。 */
    {
        MockRegIo io;
        io.Preset(Window::Smmu, 0x8058u, 0x2u);              /* TF */
        Check(DumpSmmuFaultAll(io), "fault-dump: a CB0 fault is reported");
    }
}

/* 1) ASID 唯一性与回收顺序：30 个 VM 的 ASID 互不相同、都 >= 16、不与 1/2 冲突；
 *    销毁时 TLBIASID 必须发生在页表页归还**之前**，池用量精确回落 1。 */
static VOID A650SmmuProcVmAsidAllocator()
{
    Phase2SmmuRig rig;
    Check(rig.smmu.IsSplitCb(), "phase2 asid: dual CB is up");

    constexpr UINT32 kCount = 30u;
    UINT32 vms[kCount] = {0};
    for (UINT32 i = 0; i < kCount; i++) {
        Check(rig.smmu.CreateVm((INT32)(100 + i), "proc", &vms[i]) == Result::Ok,
              "phase2 asid: CreateVm succeeds");
        Check(vms[i] >= kFirstProcVm, "phase2 asid: vm id starts at kFirstProcVm");
    }
    Check(rig.smmu.LiveProcVmCount() == kCount, "phase2 asid: 30 live process VMs");

    /* 互不相同 + 不撞固定身份（kernel=2 / gmu=1）。 */
    for (UINT32 i = 0; i < kCount; i++) {
        const UINT32 asidi = rig.smmu.VmAsidForTest(vms[i]);
        Check(asidi >= kFirstProcVm, "phase2 asid: every process ASID is >= 16");
        Check(asidi != 1u && asidi != 2u,
              "phase2 asid: no process ASID collides with CB1 (1) or CB0 kernel (2)");
        for (UINT32 j = i + 1u; j < kCount; j++) {
            Check(asidi != rig.smmu.VmAsidForTest(vms[j]),
                  "phase2 asid: process ASIDs are globally unique");
        }
    }
    /* 根表各不相同（每连接一张）。 */
    Check(rig.smmu.VmTtbr0ForTest(vms[0]) != rig.smmu.VmTtbr0ForTest(vms[1]),
          "phase2 asid: two process VMs never share a root table");

    const UINT32 used_before = rig.smmu.PtPoolUsedTables();
    const UINT32 asid0 = rig.smmu.VmAsidForTest(vms[0]);
    /* 基线：InitContext 的 ProgramBank 自己会发两次 TLBIALL（内核/GMU 上下文编程），
     * 所以"进程 VM 从不 TLBIALL"必须相对**销毁之前**计数，而不是绝对 0。 */
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiall);
    rig.io.tables_at_tlbi = 0xffffffffu;
    rig.smmu.DestroyVm(vms[0]);
    Check(rig.io.WasWritten(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiasid, asid0),
          "phase2 asid: destroy issues TLBIASID with the VM's own ASID");
    Check(rig.io.tables_at_tlbi == used_before,
          "phase2 asid: TLBIASID happens BEFORE the page tables are returned to the pool");
    Check(rig.io.CountWrites(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTlbiall) == all_before,
          "phase2 asid: destroying a process VM never issues TLBIALL");
    Check(rig.smmu.PtPoolUsedTables() == used_before - 1u,
          "phase2 asid: exactly one root table goes back to the pool");
    Check(rig.smmu.LiveProcVmCount() == kCount - 1u, "phase2 asid: live count follows destroy");
}

/* 2) 共享内核子树 L1[1]：两张进程表的 L1[1] 都等于 kernel_vm_ 的，L1[2] 各自不同；
 *    先建 VM 再往 kernel_vm_ 映射，两张表立即可见；进程表不许写/拆内核区间；
 *    DestroyVm(A) 之后 kernel_vm_ 与 VM B 的 L1[1] 完整无损。 */
static VOID A650SmmuSharedKernelSubtree()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(11, "A", &vmA) == Result::Ok, "shared l1: vm A created");
    Check(rig.smmu.CreateVm(12, "B", &vmB) == Result::Ok, "shared l1: vm B created");

    /* 各自映射一块用户窗内存，逼出各自的 L2（L1[2]）。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x400000ull, 0x1000, 0u, 2u) == Result::Ok,
          "shared l1: vm A maps in its own user window");
    Check(rig.smmu.MapUnprivAttrsVm(vmB, 0x80000000ull, 0x500000ull, 0x1000, 0u, 2u) == Result::Ok,
          "shared l1: vm B maps the SAME user VA (different page)");

    const UINT64 kern_l1 = rig.smmu.VmRootEntryForTest(kKernelVm, 1u);
    Check(kern_l1 != 0ull, "shared l1: kernel L1[1] subtree exists");
    Check(rig.smmu.VmRootEntryForTest(vmA, 1u) == kern_l1,
          "shared l1: vm A's root[1] is the kernel L2 (shared, not copied)");
    Check(rig.smmu.VmRootEntryForTest(vmB, 1u) == kern_l1,
          "shared l1: vm B's root[1] is the same kernel L2");
    Check(rig.smmu.VmRootEntryForTest(vmA, 2u) != rig.smmu.VmRootEntryForTest(vmB, 2u),
          "shared l1: each process VM owns its own L1[2] (private user window)");
    Check(rig.smmu.VmRootEntryForTest(vmA, 2u) != 0ull &&
              rig.smmu.VmRootEntryForTest(vmB, 2u) != 0ull,
          "shared l1: the private L1[2] tables are really allocated");

    /* 先建 VM、后映射内核 BO：两张进程表立即可见（共享 L2 的直接后果）。 */
    Check(rig.smmu.Map(0x70000000ull, 0x600000ull, 0x1000) == Result::Ok,
          "shared l1: map a kernel BO into the kernel window after the VMs exist");
    UINT64 leafA = 0, leafB = 0, leafK = 0;
    Check(rig.smmu.DescribeVm(vmA, 0x70000000ull, &leafA) == Result::Ok && leafA != 0ull,
          "shared l1: the new kernel mapping is immediately visible to vm A");
    Check(rig.smmu.DescribeVm(vmB, 0x70000000ull, &leafB) == Result::Ok && leafB != 0ull,
          "shared l1: ... and to vm B");
    Check(rig.smmu.DescribeVm(kKernelVm, 0x70000000ull, &leafK) == Result::Ok && leafK == leafA,
          "shared l1: the leaf is literally the same PTE (one table, not a copy)");

    /* 进程表对内核区间只读：Map / Unmap 都必须被拒（CB0 的 SQE 就在 0x61000000）。 */
    Check(rig.smmu.Map(0x61000000ull, 0x610000ull, 0x1000) == Result::Ok,
          "shared l1: map the CP SQE block in the kernel VM");
    UINT64 sqe_before = 0;
    Check(rig.smmu.DescribeVm(kKernelVm, 0x61000000ull, &sqe_before) == Result::Ok &&
              sqe_before != 0ull,
          "shared l1: the SQE leaf exists before the hostile attempt");
    Check(rig.smmu.MapVm(vmA, 0x61000000ull, 0x700000ull, 0x1000) != Result::Ok,
          "shared l1: a process VM cannot Map over the shared kernel subtree");
    rig.smmu.UnmapVm(vmA, 0x61000000ull, 0x1000);
    UINT64 sqe_after = 0;
    Check(rig.smmu.DescribeVm(kKernelVm, 0x61000000ull, &sqe_after) == Result::Ok &&
              sqe_after == sqe_before,
          "shared l1: a process VM cannot Unmap the shared kernel subtree either");

    /* 销毁 A：内核子树与 B 的视图都必须原样完好。 */
    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.VmRootEntryForTest(kKernelVm, 1u) == kern_l1,
          "shared l1: DestroyVm(A) leaves the kernel L1[1] intact");
    Check(rig.smmu.VmRootEntryForTest(vmB, 1u) == kern_l1,
          "shared l1: ... and VM B still points at it");
    UINT64 leafB_after = 0;
    Check(rig.smmu.DescribeVm(vmB, 0x70000000ull, &leafB_after) == Result::Ok &&
              leafB_after == leafB,
          "shared l1: VM B's kernel-window mapping survives A's destruction");
    rig.smmu.DestroyVm(vmB);
    Check(rig.smmu.LiveProcVmCount() == 0u, "shared l1: both VMs destroyed");
}

/* 7) v115 TLBI 阶梯（够用就停，按代价从低到高）：
 *      ① 进程 VM 的全新映射**免 TLBI**（SMMUv2 不缓存"未映射"的走表结果）；
 *      ② 覆盖已有效叶子 ⇒ 一次 TLBIASID（只丢本 VM 的 ASID）；
 *      ③ <= 512 页的撤销 ⇒ VA 级 TLBIVAL（CB0+0x620，逐页 lo/hi）；
 *      ④ > 512 页的撤销 ⇒ 一次 TLBIASID；
 *    进程 VM 永不发 TLBIALL（那会把另外 63 个进程的走表结果一起作废）；
 *    内核子树被所有 ASID 共享，变更时才用 TLBIALL。 */
static VOID A650SmmuTlbiAsidOnly()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(61, "tlbi", &vmA) == Result::Ok, "tlbi: vm created");
    const UINT32 asid = rig.smmu.VmAsidForTest(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 asid_reg = cb0 + kCbTlbiasid;
    const UINT32 all_reg = cb0 + kCbTlbiall;
    const UINT32 val_reg = cb0 + kCbTlbival;

    const UINT32 asid_before = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, all_reg);
    const UINT32 val_before = rig.io.CountWrites(Window::Smmu, val_reg);

    /* ① 首次 invalid→valid：硬件从未见过这段 VA 的翻译，0 次 TLBI。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x700000ull, 0x1000, 0u, 2u) == Result::Ok,
          "tlbi: the first process map succeeds");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIALL");
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_before,
          "tlbi: a brand-new process mapping issues ZERO TLBIVAL");

    /* ② 覆盖同一页（叶子已经有效）⇒ 必须失效，且只作废本 VM 的 ASID。 */
    Check(rig.smmu.MapUnprivAttrsVm(vmA, 0x80000000ull, 0x710000ull, 0x1000, 0u, 2u) == Result::Ok,
          "tlbi: remapping over a valid leaf succeeds");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before + 1u,
          "tlbi: overwriting a valid leaf issues exactly one TLBIASID");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "tlbi: TLBIASID carries the VM's own ASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a process remap never issues TLBIALL");

    /* ③ 小范围撤销（<= 512 页）走 VA 级 TLBIVAL，绝不退回 TLBIALL。 */
    const UINT32 asid_at_small = rig.io.CountWrites(Window::Smmu, asid_reg);
    rig.smmu.UnmapVm(vmA, 0x80000000ull, 0x1000);
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_before + 1u,
          "tlbi: a one-page unmap writes TLBIVAL (CB0+0x620) once");
    Check(rig.io.CountWrites(Window::Smmu, val_reg + kCbReg64Hi) ==
              rig.io.CountWrites(Window::Smmu, val_reg),
          "tlbi: every TLBIVAL writes the matching hi word (lo/hi stay paired)");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "tlbi: a small process unmap never issues TLBIALL");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_small,
          "tlbi: a small process unmap does not fall back to TLBIASID");

    /* ④ 大范围撤销（> 512 页）改成一次 TLBIASID：512 次 MMIO 已经比一次 ASID
     * 失效更贵，再长就纯亏。这里不需要真的先映射 513 页 —— UnmapVm 只要页表
     * 层返回 Ok 就会发失效（撤销一个未映射区间是合法的 no-op）。 */
    const UINT32 asid_at_big = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 val_at_big = rig.io.CountWrites(Window::Smmu, val_reg);
    rig.smmu.UnmapVm(vmA, 0x90000000ull, 513ull * 0x1000ull);
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_big + 1u,
          "tlbi: a >512-page unmap collapses to exactly one TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, val_reg) == val_at_big,
          "tlbi: a >512-page unmap writes no TLBIVAL at all");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "tlbi: the range-collapsed TLBIASID carries the VM's own ASID");

    Check(rig.io.WasWritten(Window::Smmu, all_reg, 1u),
          "tlbi: TLBIALL was only ever issued by the earlier kernel-side programming");

    /* 内核 VM 的映射变更必须 TLBIALL（L1[1] 内核子树被所有进程 ASID 共享）。 */
    const UINT32 all_kernel = rig.io.CountWrites(Window::Smmu, all_reg);
    Check(rig.smmu.Map(0x70000000ull, 0x710000ull, 0x1000) == Result::Ok,
          "tlbi: kernel map succeeds");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_kernel + 1u,
          "tlbi: a kernel map issues TLBIALL (shared by every process ASID)");

    rig.smmu.DestroyVm(vmA);
}

/* 9) 64 并发全成功 + 第 65 个被拒；反复建/映射/拆 100 次零泄漏。 */
static VOID A650SmmuProcVmCapacityAndChurn()
{
    Phase2SmmuRig rig;
    UINT32 vms[kMaxProcVms] = {0};
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        const Result r = rig.smmu.CreateVm((INT32)(200 + i), "churn", &vms[i]);
        Check(r == Result::Ok, "capacity: all 64 concurrent process VMs are created");
        if (r != Result::Ok) return;
    }
    Check(rig.smmu.LiveProcVmCount() == kMaxProcVms, "capacity: 64 live VMs");
    UINT32 overflow = 0;
    const Result r65 = rig.smmu.CreateVm(999, "overflow", &overflow);
    Check(r65 == Result::MemoryFailed || r65 == Result::Busy,
          "capacity: the 65th concurrent VM is refused");
    Check(rig.smmu.LiveProcVmCount() == kMaxProcVms, "capacity: the refusal did not leak a slot");
    for (UINT32 i = 0; i < kMaxProcVms; i++) rig.smmu.DestroyVm(vms[i]);
    Check(rig.smmu.LiveProcVmCount() == 0u, "capacity: all 64 destroyed");

    /* 基线：内核子树（L1[1] 的 L2 + 根表）已经建好，之后每次 churn 必须精确回到这里。 */
    const UINT32 baseline = rig.smmu.PtPoolUsedTables();
    for (UINT32 i = 0; i < 100u; i++) {
        UINT32 vm = 0;
        if (rig.smmu.CreateVm((INT32)(300 + i), "cycle", &vm) != Result::Ok) {
            Check(false, "churn: CreateVm must succeed on every cycle");
            break;
        }
        if (rig.smmu.MapUnprivAttrsVm(vm, 0x80000000ull, 0x800000ull + (UINT64)i * 0x1000ull,
                                      0x1000, 0u, 2u) != Result::Ok) {
            Check(false, "churn: per-cycle map must succeed");
        }
        rig.smmu.UnmapVm(vm, 0x80000000ull, 0x1000);
        rig.smmu.DestroyVm(vm);
        if (rig.smmu.LiveProcVmCount() != 0u) {
            Check(false, "churn: live VM count must return to 0 every cycle");
            break;
        }
    }
    Check(rig.smmu.LiveProcVmCount() == 0u, "churn: 100 create/map/destroy cycles leak no VM");
    Check(rig.smmu.PtPoolUsedTables() == baseline,
          "churn: the page-table pool returns to its baseline (no table leak)");
}

/* ======================================================================== *
 * v115 新特性回归
 *   - MapExtentsVm：N 段一个临界区、至多一次 TLBI、中途失败整段回滚
 *   - A650SmmuPageTable：O(1) L3 索引（LUT）+ 2 MiB 段式 Unmap
 *   - WriteWptrFenced：GMU/AHB 失联（0xffffffff）1+4 次即 fail-closed
 *   - 切表栅栏：切表后首包 CP_WAIT_FOR_IDLE(0x26) + CP_WAIT_FOR_ME(0x13)
 *   - A650BoArena::LookupMany（锁内区间/归属/ASID 校验）+ care_ 索引不变式
 * ======================================================================== */

/* 10) MapExtentsVm：批量多段映射的 TLBI 账与失败回滚。 */
static VOID A650SmmuMapExtentsVm()
{
    Phase2SmmuRig rig;
    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(81, "extents", &vmA) == Result::Ok, "extents: vm created");
    const UINT32 asid = rig.smmu.VmAsidForTest(vmA);
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 asid_reg = cb0 + kCbTlbiasid;
    const UINT32 all_reg = cb0 + kCbTlbiall;
    UINT64 leaf = 0;

    const UINT32 asid_before = rig.io.CountWrites(Window::Smmu, asid_reg);
    const UINT32 all_before = rig.io.CountWrites(Window::Smmu, all_reg);

    /* 三段首尾紧邻：pa/bytes 各不相同，IOVA 上必须按累计偏移落位。 */
    SmmuExtent segs[3] = {{0x700000ull, 0x10000u}, {0x900000ull, 0x20000u}, {0xC00000ull, 0x1000u}};
    Check(rig.smmu.MapExtentsVm(vmA, 0x80000000ull, segs, 3u, 0u, 2u) == Result::Ok,
          "extents: three segments map in one call");
    Check(rig.smmu.DescribeVm(vmA, 0x80000000ull, &leaf) == Result::Ok &&
              leaf == (0x700000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 0 lands at the requested iova");
    Check(rig.smmu.DescribeVm(vmA, 0x80010000ull, &leaf) == Result::Ok &&
              leaf == (0x900000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 1 lands right after segment 0 (contiguous iova)");
    Check(rig.smmu.DescribeVm(vmA, 0x80030000ull, &leaf) == Result::Ok &&
              leaf == (0xC00000ull | A650SmmuPageTable::kLeafUnpriv),
          "extents: segment 2 lands at the accumulated offset");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before,
          "extents: a fresh batch issues ZERO TLBIASID (SMMUv2 caches no negatives)");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: a fresh batch issues ZERO TLBIALL");

    /* 覆盖同一批段（叶子已有效）：整批只发一次 TLBIASID，且带本 VM 的 ASID。 */
    SmmuExtent over[2] = {{0x1000000ull, 0x1000u}, {0x1010000ull, 0x1000u}};
    Check(rig.smmu.MapExtentsVm(vmA, 0x80000000ull, over, 2u, 1u, 3u) == Result::Ok,
          "extents: two segments remap over valid leaves");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_before + 1u,
          "extents: an overwriting batch issues exactly ONE TLBIASID");
    Check(rig.io.WasWritten(Window::Smmu, asid_reg, asid),
          "extents: the batch TLBI carries the VM's own ASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: a batch never issues TLBIALL");
    Check(rig.smmu.DescribeVm(vmA, 0x80000000ull, &leaf) == Result::Ok &&
              leaf == (0x1000000ull | A650SmmuPageTable::LeafUnprivFor(1, 3)),
          "extents: the remap encodes the new (writeback, shareability) leaf");

    /* ---- 中途失败整段回滚 ----
     * 把这张表的 L3 槽位烧到 kL3Slots-1，再交一批 2 段：第 1 段吃掉最后一个槽，
     * 第 2 段建表失败（MemoryFailed）⇒ 已映射的第 1 段也必须被撤销，绝不留
     * 指向已释放物理页的有效 PTE。 */
    const UINT32 kL3Slots = A650SmmuPageTable::kL3Slots;
    UINT32 burnt = 1u;   /* 0x80000000 那一段已经占了一张 L3 */
    for (UINT32 i = 1u; burnt + 1u < kL3Slots; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        if (rig.smmu.MapUnprivAttrsVm(vmA, iova, 0x2000000ull + (UINT64)i * 0x1000ull,
                                      0x1000u, 0u, 2u) != Result::Ok) {
            Check(false, "extents: burning L3 slots must keep succeeding");
            break;
        }
        ++burnt;
    }
    const UINT64 failIova = 0x80000000ull + (UINT64)burnt * 0x200000ull;
    /* 第 1 段铺满一整个 2 MiB 块（吃掉最后一个 L3 槽），第 2 段落在**下一个块**：
     * 那一段的 Pass 1 必须再要一张 L3，拿不到就整批失败。 */
    SmmuExtent bad[2] = {{0x3000000ull, 0x200000u}, {0x3200000ull, 0x1000u}};
    const UINT32 asid_at_bad = rig.io.CountWrites(Window::Smmu, asid_reg);
    Check(rig.smmu.MapExtentsVm(vmA, failIova, bad, 2u, 0u, 2u) == Result::MemoryFailed,
          "extents: the 2nd segment cannot get an L3 table (MemoryFailed)");
    Check(rig.smmu.DescribeVm(vmA, failIova, &leaf) == Result::Ok && leaf == 0ull,
          "extents: a mid-batch failure rolls back the already mapped segment");
    Check(rig.smmu.DescribeVm(vmA, failIova + 0x1000ull, &leaf) == Result::Ok && leaf == 0ull,
          "extents: every page of the rolled-back segment is cleared");
    Check(rig.smmu.DescribeVm(vmA, failIova + 0x200000ull, &leaf) == Result::Ok && leaf == 0ull,
          "extents: the failing segment leaves no leaf either");
    Check(rig.io.CountWrites(Window::Smmu, asid_reg) == asid_at_bad + 1u,
          "extents: the rollback issues exactly one TLBIASID");
    Check(rig.io.CountWrites(Window::Smmu, all_reg) == all_before,
          "extents: the rollback never issues TLBIALL");

    /* 回滚只清叶子、不还表（表在 DestroyVm 时才回池）：失败段的那个块仍然没有 L3，
     * 再交一次必须**继续失败**，绝不能悄悄报 Ok（否则等于"叶子没写进去却成功"）。 */
    Check(rig.smmu.MapExtentsVm(vmA, failIova + 0x200000ull, &bad[1], 1u, 0u, 2u) ==
              Result::MemoryFailed,
          "extents: the L3 budget stays exhausted after a rollback");
    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.LiveProcVmCount() == 0u, "extents: the VM tears down cleanly");
}

/* 11) A650SmmuPageTable：O(1) L3 索引（每个 L2 槽一张 512 项 UINT16 表）+
 *     2 MiB 段式 Unmap（每段一次 FindL3，而不是逐页线性扫描）。 */
static VOID A650SmmuPageTableLut()
{
    Check(A650SmmuPageTable::kFastL1 == 4u,
          "pt lut: the O(1) window covers L1[0..3] (first 4 GiB)");
    Check(A650SmmuPageTable::kL3Slots == 1056u && A650SmmuPageTable::kL2Slots == 8u,
          "pt lut: slot capacities are unchanged");

    A650SmmuPageTable pt;
    Check(pt.Alloc() == Result::Ok, "pt lut: root allocated");
    const UINT64 priv = A650SmmuPageTable::kLeafPriv;
    UINT64 l1 = 0, l2 = 0, l3 = 0;

    Check(pt.Map(0x80000000ull, 0x1000000ull, 0x2000, priv) == Result::Ok,
          "pt lut: two pages in the first 2 MiB block");
    /* 208 个 2 MiB 块（= 208 张 L3，l3_ 会扩容若干次）：每块一页，PA 互不相同。
     * 扩容后 LUT 里存的是**下标**（不是指针），所以扩容不影响命中。 */
    BOOL bulk_ok = true;
    for (UINT32 i = 1u; i < 208u; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        if (pt.Map(iova, 0x2000000ull + (UINT64)i * 0x200000ull, 0x1000, priv) != Result::Ok) {
            bulk_ok = false;
            break;
        }
    }
    Check(bulk_ok, "pt lut: mapping one page per 2 MiB block must succeed");
    Check(pt.Map(0x100000000ull, 0x40000000ull, 0x1000, priv) == Result::Ok,
          "pt lut: a page above 4 GiB falls back to the linear scan");

    BOOL lut_hits = true;
    for (UINT32 i = 0u; i < 208u; ++i) {
        const UINT64 iova = 0x80000000ull + (UINT64)i * 0x200000ull;
        UINT64 el1 = 0, el2 = 0, el3 = 0;
        const UINT64 want = (i == 0u) ? 0x1000000ull
                                      : (0x2000000ull + (UINT64)i * 0x200000ull);
        if (pt.Describe(iova, &el1, &el2, &el3) != Result::Ok || el3 != (want | priv)) {
            lut_hits = false;
            break;
        }
    }
    Check(lut_hits, "pt lut: every block resolves to its own leaf after the LUT grew");
    Check(pt.Describe(0x100000000ull, &l1, &l2, &l3) == Result::Ok &&
              l3 == (0x40000000ull | priv),
          "pt lut: the linear-scan fallback above 4 GiB is correct too");

    /* 2 MiB 段式 Unmap：一段只查一次 L3，只清这一段覆盖的叶子。 */
    Check(pt.Unmap(0x80000000ull, 0x400000ull) == Result::Ok, "pt lut: a 4 MiB unmap succeeds");
    Check(pt.Describe(0x80000000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: block 0's first leaf is cleared");
    Check(pt.Describe(0x80001000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: block 0's second leaf is cleared");
    Check(pt.Describe(0x80200000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the next block is cleared as well");
    Check(pt.Describe(0x80400000ull, &l1, &l2, &l3) == Result::Ok && l3 != 0ull,
          "pt lut: the block past the requested range is untouched");

    /* 跨段撤销：结束点落在下一段的第 1 页之后 ⇒ 只清到那里，不能多清一页。 */
    Check(pt.Map(0x80400000ull, 0x1040000ull, 0x2000, priv) == Result::Ok,
          "pt lut: block 2 re-mapped with two pages");
    Check(pt.Map(0x80600000ull, 0x1060000ull, 0x2000, priv) == Result::Ok,
          "pt lut: block 3 mapped with two pages");
    Check(pt.Unmap(0x80400000ull, 0x201000ull) == Result::Ok,
          "pt lut: a range crossing a 2 MiB boundary unmaps");
    Check(pt.Describe(0x80400000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the crossed block is cleared");
    Check(pt.Describe(0x80600000ull, &l1, &l2, &l3) == Result::Ok && l3 == 0ull,
          "pt lut: the range's last page is cleared");
    Check(pt.Describe(0x80601000ull, &l1, &l2, &l3) == Result::Ok && l3 != 0ull,
          "pt lut: the page right after the range survives");

    /* 共享内核子树（L1[1]）的叶子归 kernel_vm_ 所有：撤销必须整段拒绝。 */
    A650SmmuPageTable proc;
    Check(proc.Alloc() == Result::Ok, "pt lut: process table allocated");
    Check(proc.BindSharedL1(1u, 0x40000000ull | 3ull) == Result::Ok,
          "pt lut: the kernel subtree is bound as a shared L1 slot");
    Check(proc.Unmap(0x40000000ull, 0x1000) == Result::Argument,
          "pt lut: unmapping inside the shared kernel subtree is refused");
    Check(proc.Map(0x40000000ull, 0x100000ull, 0x1000, priv) == Result::Argument,
          "pt lut: mapping inside the shared kernel subtree is refused");
    pt.Free();
    proc.Free();
}

/* 1) 真实 A650Smmu 的只读编码面：VmTtbr0 / VmAsid / ReadCbTtbr0 / NoteActiveVm。
 *    这四条是 CP 环内切表的全部输入与唯一实证，任何一条编码漂移都会让包发进错误
 *    的地址空间（跨进程串显存 / 随机 translation fault）。 */
static VOID A650SmmuCpTableEncoding()
{
    /* ① 未 Start：CB0.TTBR0 是上电/固件残留值，必须按 0 报；根表未建时 VmTtbr0
     *    也必须 fail-closed 返回 0（只回 ASID 的编码会让硬件从物理 0 走表）。 */
    {
        Phase2Io io;
        GpuPlatformData data = SmmuTestData();
        A650Smmu cold(io, data);
        Check(cold.ReadCbTtbr0() == 0ull, "v116 enc: ReadCbTtbr0 is 0 before Start()");
        Check(cold.VmAsid(kKernelVm) == 2u, "v116 enc: the kernel identity is ASID 2 from construction");
        Check(cold.VmTtbr0(kKernelVm) == 0ull,
              "v116 enc: a VM without a root table encodes TTBR0 = 0 (fail-closed)");
    }

    Phase2SmmuRig rig;
    const UINT64 kern = rig.smmu.VmTtbr0(kKernelVm);
    Check(kern != 0ull, "v116 enc: the kernel TTBR0 is programmable after InitContext");
    Check(((kern >> 48) & 0xffffull) == (UINT64)rig.smmu.VmAsid(kKernelVm),
          "v116 enc: TTBR0[63:48] carries the ASID");
    Check(rig.smmu.VmAsid(kKernelVm) == 2u, "v116 enc: CB0 kernel ASID is 2");
    Check((kern & 0xfffull) == 0ull, "v116 enc: TTBR0's root PA is 4 KiB aligned");
    Check(rig.smmu.VmAsid(kGmuVm) == 1u && rig.smmu.VmTtbr0(kGmuVm) != kern,
          "v116 enc: CB1 keeps its own identity (ASID 1, different root)");

    /* ② 低编号 VM 一律折到 CB0 的 kernel_vm_（fail-safe），绝不折成 GMU；
     *    高位但未建的进程 VM 一律 0（fail-closed）。 */
    Check(rig.smmu.VmTtbr0(2u) == kern && rig.smmu.VmAsid(2u) == 2u,
          "v116 enc: a low VM id folds onto the CB0 kernel space (never onto CB1)");
    Check(rig.smmu.VmTtbr0(0xffffffffu) == 0ull,
          "v116 enc: VM 0xffffffff has no encoding (no out-of-bounds slot read)");
    Check(rig.smmu.VmTtbr0(kFirstProcVm) == 0ull && rig.smmu.VmAsid(kFirstProcVm) == 0u,
          "v116 enc: an unallocated process VM id encodes no TTBR0 (fail-closed)");

    UINT32 vmA = 0;
    Check(rig.smmu.CreateVm(0, "enc", &vmA) == Result::Ok, "v116 enc: process VM created");
    const UINT64 ttbrA = rig.smmu.VmTtbr0(vmA);
    const UINT32 asidA = rig.smmu.VmAsid(vmA);
    Check(ttbrA != 0ull && asidA >= kFirstProcVm, "v116 enc: a process VM has its own ASID >= 16");
    Check(((ttbrA >> 48) & 0xffffull) == (UINT64)asidA,
          "v116 enc: a process VM's TTBR0 also encodes its ASID in the top 16 bits");
    Check(rig.smmu.VmTtbr0ForTest(vmA) == ttbrA,
          "v116 enc: VmTtbr0 agrees with the diagnostic encoding");

    /* ③ NoteActiveVm 只改软件记录，零 MMIO。 */
    const size_t writes0 = rig.io.writes.size();
    rig.smmu.NoteActiveVm(vmA);
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm updates the software active VM");
    Check(rig.io.writes.size() == writes0,
          "v116 enc: NoteActiveVm performs zero SMMU MMIO writes");
    rig.smmu.NoteActiveVm(kGmuVm);   /* CB1 的地址空间不是 CB0 的目标 */
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm refuses the GMU (CB1) space");
    rig.smmu.NoteActiveVm(40u);      /* 不存在的高位 VM */
    Check(rig.smmu.ActiveVm() == vmA, "v116 enc: NoteActiveVm refuses an unknown VM id");
    Check(rig.io.writes.size() == writes0,
          "v116 enc: every refused NoteActiveVm is still zero-MMIO");

    /* ④ ReadCbTtbr0 是硬件的实时回读：ActivateVm 之后必须逐位等于编码值。 */
    Check(rig.smmu.ActivateVm(vmA) == Result::Ok, "v116 enc: ActivateVm(A) succeeds");
    Check(rig.smmu.ReadCbTtbr0() == ttbrA,
          "v116 enc: ReadCbTtbr0 returns exactly what was programmed");
    Check(rig.smmu.ActivateVm(kKernelVm) == Result::Ok, "v116 enc: restore the kernel VM");
    Check(rig.smmu.ReadCbTtbr0() == kern, "v116 enc: the kernel table is back on CB0");

    rig.smmu.DestroyVm(vmA);
    Check(rig.smmu.VmTtbr0(vmA) == 0ull && rig.smmu.VmAsid(vmA) == 0u,
          "v116 enc: a destroyed VM stops encoding a TTBR0 (no dangling root PA)");
}

/* 4) SMMU P1：2 MiB Block 大页（独立实例上显式打开；默认配置一个字节都不动）。
 *    32 MiB 双对齐 -> root + 1 张 L2 / 16 个 Block / 0 张 L3；部分 Unmap 拆块后
 *    余下 511 页逐页等价；整块 Unmap 只发 TLBIASID。 */
static VOID A650SmmuLargePages()
{
    Phase2SmmuRig rig;
    const UINT32 pool_base = rig.smmu.PtPoolUsedTables();
    rig.smmu.EnableLargePages(true);
    rig.smmu.EnableL3Reclaim(true);
    Check(rig.smmu.IsSplitCb(), "v116 large: dual CB is up");

    UINT32 vm = 0;
    Check(rig.smmu.CreateVm(0, "large", &vm) == Result::Ok, "v116 large: VM created");
    const UINT32 pool_vm = rig.smmu.PtPoolUsedTables();
    Check(pool_vm == pool_base + 2u,
          "v116 large: VM creation costs the shared kernel L2 + its own root (2 tables)");

    const UINT64 va = 0x80000000ull;
    const UINT64 pa = 0x40000000ull;
    const BYTES bytes = 0x2000000ull;   /* 32 MiB = 16 x 2 MiB */
    UINT64 large0 = 0, l3r0 = 0, tval0 = 0, tasid0 = 0;
    rig.smmu.SmmuStats(&large0, &l3r0, &tval0, &tasid0);
    Check(rig.smmu.MapUnprivAttrsVm(vm, va, pa, bytes, 0u, 2u) == Result::Ok,
          "v116 large: 32 MiB maps in one call");
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 1u,
          "v116 large: 32 MiB of blocks costs exactly one L2 and zero L3 tables");
    UINT64 large1 = 0, l3r1 = 0, tval1 = 0, tasid1 = 0;
    rig.smmu.SmmuStats(&large1, &l3r1, &tval1, &tasid1);
    Check(large1 - large0 >= 16ull, "v116 large: SmmuStats reports at least 16 block mappings");

    const UINT64 attrs = A650SmmuPageTable::LeafUnprivFor(0u, 2u) & 0xffcull;
    BOOL blocksOk = true;
    for (UINT32 i = 0; i < 16u; ++i) {
        UINT64 leaf = 0;
        if (rig.smmu.DescribeVm(vm, va + (UINT64)i * 0x200000ull, &leaf) != Result::Ok ||
            (leaf & 3ull) != 1ull ||
            (leaf & 0x0000ffffffe00000ull) != (pa + (UINT64)i * 0x200000ull) ||
            (leaf & 0xffcull) != attrs) {
            blocksOk = false;
        }
    }
    Check(blocksOk, "v116 large: every 2 MiB L2 entry is a block leaf with the right PA/attrs");

    /* Describe 落在块内部（非块首）必须返回同一条 Block 描述符，绝不当 L3 指针解引用。 */
    UINT64 leaf_head = 0, leaf_inside = 0;
    Check(rig.smmu.DescribeVm(vm, va + 4ull * 0x200000ull, &leaf_head) == Result::Ok &&
              rig.smmu.DescribeVm(vm, va + 4ull * 0x200000ull + 0x1234ull, &leaf_inside) ==
                  Result::Ok,
          "v116 large: Describe works at and inside a block");
    Check(leaf_inside == leaf_head,
          "v116 large: an address inside a block describes the same block leaf (no L3 deref)");

    /* 部分 Unmap（块内第 4 KiB 页）必须拆块：余下 511 页 PA/属性逐页等价。 */
    const UINT64 block0 = pa;
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 1u, "v116 large: split baseline before the unmap");
    rig.smmu.UnmapVm(vm, va + 0x3000ull, 0x1000ull);
    Check(rig.smmu.PtPoolUsedTables() == pool_vm + 2u,
          "v116 large: a partial unmap splits the block into one L3 table");
    BOOL splitOk = true;
    UINT32 kept = 0;
    for (UINT32 k = 0; k < 512u; ++k) {
        UINT64 leaf = 0;
        if (rig.smmu.DescribeVm(vm, va + (UINT64)k * 0x1000ull, &leaf) != Result::Ok) {
            splitOk = false;
            continue;
        }
        if (k == 3u) {
            if (leaf != 0ull) splitOk = false;       /* 被撤的那一页 */
            continue;
        }
        if ((leaf & 3ull) != 3ull ||
            (leaf & 0x0000fffffffff000ull) != (block0 + (UINT64)k * 0x1000ull) ||
            (leaf & 0xffcull) != attrs) {
            splitOk = false;
        } else {
            ++kept;
        }
    }
    Check(splitOk && kept == 511u,
          "v116 large: after the split all 511 remaining pages keep their PA and attributes");

    /* 整块 Unmap：Block 的覆盖面是 2 MiB，逐页 TLBIVAL 不足 ⇒ 必须升级为一次 TLBIASID。 */
    UINT64 tv0 = 0, ta0 = 0;
    rig.smmu.SmmuStats(nullptr, nullptr, &tv0, &ta0);
    rig.smmu.UnmapVm(vm, va + 0x200000ull, 0x200000ull);   /* 第 2 个块，完整 2 MiB */
    UINT64 tv1 = 0, ta1 = 0;
    rig.smmu.SmmuStats(nullptr, nullptr, &tv1, &ta1);
    Check(ta1 == ta0 + 1ull, "v116 large: a whole-block unmap emits exactly one TLBIASID");
    Check(tv1 == tv0, "v116 large: a whole-block unmap emits zero per-page TLBIVAL");
    {
        UINT64 leaf = 1ull;
        Check(rig.smmu.DescribeVm(vm, va + 0x200000ull + 0x1000ull, &leaf) == Result::Ok &&
                  leaf == 0ull,
              "v116 large: the whole 2 MiB block is gone after the block unmap");
    }

    /* 默认配置回归：另起一个实例、**不打开**大页，同一段地址必须逐页 4 KiB 叶子。 */
    {
        Phase2SmmuRig def;
        UINT32 vm2 = 0;
        Check(def.smmu.CreateVm(0, "default", &vm2) == Result::Ok, "v116 large: default VM created");
        Check(def.smmu.MapUnprivAttrsVm(vm2, 0x80000000ull, 0x40000000ull, 0x200000ull, 0u, 2u) ==
                  Result::Ok,
              "v116 large: default (large pages off) maps 2 MiB");
        UINT64 leaf = 0;
        Check(def.smmu.DescribeVm(vm2, 0x80000000ull, &leaf) == Result::Ok &&
                  (leaf & 3ull) == 3ull,
              "v116 large: the default path still produces 4 KiB leaf descriptors (v115 behavior)");
        UINT64 n = 0;
        def.smmu.SmmuStats(&n, nullptr, nullptr, nullptr);
        Check(n == 0ull, "v116 large: the default path records no block mappings");
        def.smmu.DestroyVm(vm2);
    }

    rig.smmu.DestroyVm(vm);
    /* 销毁只归还**本 VM 自有**的表（root + L2 + 拆出来的 L3）；共享的内核 L1[1] 子树
     * 必须留给后续进程 VM，所以基线是 pool_vm - 1。再跑一轮 open/close 证明没有泄漏。 */
    Check(rig.smmu.PtPoolUsedTables() == pool_vm - 1u,
          "v116 large: destroying the VM returns its root/L2/L3 to the pool (no leak)");
    {
        UINT32 again = 0;
        Check(rig.smmu.CreateVm(0, "large-again", &again) == Result::Ok,
              "v116 large: a second VM can be created");
        Check(rig.smmu.PtPoolUsedTables() == pool_vm,
              "v116 large: the second VM reuses the shared kernel subtree (same footprint)");
        Check(rig.smmu.MapUnprivAttrsVm(again, 0x80000000ull, 0x40000000ull, 0x200000ull, 0u, 2u) ==
                  Result::Ok,
              "v116 large: the second VM maps a block");
        rig.smmu.DestroyVm(again);
        Check(rig.smmu.PtPoolUsedTables() == pool_vm - 1u,
              "v116 large: open/close cycles leave the pool at the same baseline");
    }
}

/* 5) 空 L3 回收的三步纪律（UAF 红线）：解链 → TLBI → DrainRetiredL3 才还池。
 *    用独立页表 + 外部池，直接观测"父 L2 项清零但表还在池里"。 */
static VOID A650SmmuL3Reclaim()
{
    A650PtPool pool;
    Check(pool.EnsureCapacity(16u) == Result::Ok, "v116 l3: pool pre-grow");
    A650SmmuPageTable pt;
    pt.SetPool(&pool);
    Check(pt.Alloc() == Result::Ok, "v116 l3: page table allocated");
    pt.SetReclaimEmptyL3(true);
    const UINT32 base = pool.UsedTables();

    const UINT64 va = 0x80000000ull;
    const UINT64 pa = 0x40000000ull;
    Check(pt.Map(va, pa, 0x1000ull, A650SmmuPageTable::LeafUnprivFor(0u, 2u)) == Result::Ok,
          "v116 l3: 4 KiB mapping created");
    Check(pool.UsedTables() == base + 2u, "v116 l3: mapping costs one L2 + one L3");
    Check((pt.L2EntryForTest(va) & 3ull) == 3ull,
          "v116 l3: the parent L2 entry points at the L3 table");

    Check(pt.Unmap(va, 0x1000ull) == Result::Ok, "v116 l3: the only page is unmapped");
    Check(pt.L2EntryForTest(va) == 0ull,
          "v116 l3: the empty L3 is de-linked from its parent L2 (entry cleared)");
    Check(pool.UsedTables() == base + 2u,
          "v116 l3: the de-linked table is NOT returned to the pool before TLBI");
    Check(pt.RetiredL3Pending() == 1u, "v116 l3: exactly one table waits in the retired queue");
    Check(pt.ReclaimedL3Count() == 0ull, "v116 l3: nothing is counted as reclaimed yet");

    Check(pt.DrainRetiredL3() == 1u, "v116 l3: drain retires the table after TLBI");
    Check(pt.RetiredL3Pending() == 0u && pool.UsedTables() == base + 1u,
          "v116 l3: only after the drain does the L3 table go back to the pool");
    Check(pt.ReclaimedL3Count() == 1ull, "v116 l3: the reclaim telemetry advances");

    /* 回收后同一地址可以重新映射（新 L3 而不是复用已归还的表）。 */
    Check(pt.Map(va, pa, 0x1000ull, A650SmmuPageTable::LeafUnprivFor(0u, 2u)) == Result::Ok,
          "v116 l3: remapping after reclaim succeeds");
    Check((pt.L2EntryForTest(va) & 3ull) == 3ull && pool.UsedTables() == base + 2u,
          "v116 l3: the remap allocates a fresh L3 table");
    Check(pt.Unmap(va, 0x1000ull) == Result::Ok && pt.DrainRetiredL3() == 1u,
          "v116 l3: the second cycle drains cleanly too");
    Check(pool.UsedTables() == base + 1u, "v116 l3: the pool is back to the L2-only footprint");
    pt.Free();
    Check(pool.UsedTables() == 0u, "v116 l3: Free() returns the remaining L2 + root");
}

/* 6) A650PtPool::EnsureCapacity：锁外预扩容后 FreeCount 达标，且不增加 UsedTables。 */
static VOID A650PtPoolPreGrow()
{
    A650PtPool pool;
    Check(pool.FreeCount() == 0u && pool.UsedTables() == 0u,
          "v116 ptpool: a fresh pool has no chunk and no used table");
    Check(pool.EnsureCapacity(0u) == Result::Ok, "v116 ptpool: ensure(0) is a no-op");
    Check(pool.ChunkCount() == 0u, "v116 ptpool: ensure(0) allocates nothing");

    Check(pool.EnsureCapacity(130u) == Result::Ok, "v116 ptpool: ensure(130) pre-grows");
    Check(pool.FreeCount() >= 130u, "v116 ptpool: FreeCount meets the requested minimum");
    Check(pool.UsedTables() == 0u && pool.PeakTables() == 0u,
          "v116 ptpool: pre-growing never counts as a used/peak table");

    const UINT32 free_before = pool.FreeCount();
    PtTable tables[70]{};
    BOOL allocOk = true;
    for (UINT32 i = 0; i < 70u; ++i) {
        if (pool.AllocTable(&tables[i]) != Result::Ok) allocOk = false;
    }
    Check(allocOk, "v116 ptpool: 70 tables allocate from the pre-grown chunks");
    Check(pool.UsedTables() == 70u, "v116 ptpool: UsedTables tracks the allocations");
    Check(pool.FreeCount() == free_before - 70u, "v116 ptpool: FreeCount drops by exactly 70");
    for (UINT32 i = 0; i < 70u; ++i) (void)pool.FreeTable(tables[i]);
    Check(pool.UsedTables() == 0u, "v116 ptpool: every table is returned");

    /* 上限打满：不扩容、不假装成功（锁内 AllocTable 会如实报 MemoryFailed）。 */
    A650PtPool capped;
    capped.SetMaxChunks(2u);
    Check(capped.EnsureCapacity(200u) == Result::MemoryFailed,
          "v116 ptpool: ensure() reports MemoryFailed at the chunk cap");
    Check(capped.ChunkCount() == 2u && capped.FreeCount() == 128u,
          "v116 ptpool: the capped pool stops at two chunks (128 free tables)");
    Check(capped.UsedTables() == 0u, "v116 ptpool: a failed pre-grow still uses no table");
}

VOID RunSmmuTests()
{
    A650SmmuStaticStart();
    A650PageTableContract();
    VtcrEncoding();
    A650SmmuSplitRouting();
    A650SmmuCb1Programming();
    A650SmmuCb1ProbeFailClosed();
    A650SmmuAsidWidthProbe();
    A650SmmuStopBothBanks();
    A650PtPoolChunks();
    A650SmmuPageTableOnDemand();
    A650SmmuPageTableMidMapExhaustion();
    A650SmmuLiveVerifyAndFaultDump();
    A650SmmuProcVmAsidAllocator();
    A650SmmuSharedKernelSubtree();
    A650SmmuTlbiAsidOnly();
    A650SmmuProcVmCapacityAndChurn();
    A650SmmuMapExtentsVm();
    A650SmmuPageTableLut();
    A650SmmuCpTableEncoding();
    A650SmmuLargePages();
    A650SmmuL3Reclaim();
    A650PtPoolPreGrow();
}
