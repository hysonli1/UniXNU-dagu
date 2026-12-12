/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Smmu.h"
#include "A650SmmuRegs.h"
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLocks.h>
/* PE_parse_boot_argn：内核启动参数解析（pexpert/pexpert.h:347）。签名必须与
 * pexpert.h **逐字相同**（boolean_t 返回值、int 长度）：IOKit 头会把 pexpert.h
 * 拉进来，extern "C" 下参数相同而返回值不同不能重载，会直接编译失败
 * （cp/A650Cp.cpp 有同一条注释，dagu-gpu-async 也走这个入口）。 */
extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {

namespace {
/* GAP-22 Phase 1 探针用的“可识别”值：ASID 0x1234 + PA 0x12345 << 12。
 * 回读能区分三种硬件行为：全 0（CB1 不可写）、只有低 8 位 ASID（8-bit ASID）、
 * 原样保留（16-bit ASID）。 */
constexpr UINT64 kProbeAsid = 0x1234ull;
constexpr UINT64 kProbePa = 0x12345000ull;
constexpr UINT64 kProbeTtbr0 = (kProbeAsid << 48) | kProbePa;

/* TTBR0 只比较硬件真的实现的字段：ASID[63:48] 与 PA[39:12]。
 * 中间那几位保留位在真机上有实现定义行为，逐位相等会报假失败。 */
constexpr UINT64 kTtbr0Mask = (0xffffull << 48) | (((1ull << 28) - 1ull) << 12);
BOOL SameTtbr0(UINT64 a, UINT64 b) { return (a & kTtbr0Mask) == (b & kTtbr0Mask); }

/* SMMU Trace 事件号：DebugUtil v2 的强类型事件表（common/DebugUtil/TraceEvents.def
 * 的 TAG_GPU/GPU_SMMU 段）：0x20 MapBatch、0x21 Unmap、0x22 TLBI、0x23 ActivateVm、
 * 0x24 CreateVm。这里直接用具名枚举（TraceEv_GPU_SMMU_*），不写字面量 —— 事件表是
 * 唯一来源，改名/改号会在这里编译失败而不是静默错位。 */
constexpr UINT32 kEvSmmuMap = (UINT32)TraceEv_GPU_SMMU_MapBatch;
constexpr UINT32 kEvSmmuUnmap = (UINT32)TraceEv_GPU_SMMU_Unmap;
constexpr UINT32 kEvSmmuTlbi = (UINT32)TraceEv_GPU_SMMU_TLBI;
constexpr UINT32 kEvSmmuActivate = (UINT32)TraceEv_GPU_SMMU_ActivateVm;
constexpr UINT32 kEvSmmuCreate = (UINT32)TraceEv_GPU_SMMU_CreateVm;

/* P0：VA 级 TLBI 的页数上限。<= 512 页（2 MiB，正好一张 L3 表的覆盖面）时逐页写
 * TLBIVAL；更长的区间改为一次 TLBIASID（512 次 MMIO 写已经比一次 ASID 失效贵，
 * 再长就纯亏）。 */
constexpr UINT32 kTlbiVaMaxPages = 512u;
/* TLBSYNC 之后先紧循环直读 TLBSTATUS 的次数（不睡眠）。SMMU-500 上一次局部失效
 * 通常几个周期就完成，旧代码每次都先 DelayUs(10) 再读，等于把每次映射都拖慢 10 us。 */
constexpr UINT32 kTlbiSpinTries = 32u;
/* 紧循环仍未完成时的退避轮数（每轮 10 us）—— 与旧实现的总预算同量级。 */
constexpr UINT32 kTlbiSleepTries = 100u;
constexpr UINT32 kSmmuPageMask = 0xfffu;

/* v116：`dagu-gpu-actlr=1` 时写进 CB ACTLR 的 vendor 值（qcom,actlr = 0x32B）。
 * 0x32B 的 bit1 就是 CPRE（MMU-500 errata 841119 / 826419），另外它同时置了预取/
 * 取指相关的实现定义位。**默认路径完全不碰它**（只清 CPRE），保持已验证稳定行为。 */
constexpr UINT32 kActlrQcom = 0x32bu;
/* S2CR.SHCFG = NSH。arm-smmu-regs.h 里 `S2CR_SHCFG_NSH = 0`（SHCFG[9:8]=0b00 =
 * Non-shareable），与 sCR0.SHCFG 的 NSH 编码（0b11，见 A650SmmuRegs.h）是两个
 * 不同字段的不同编码 —— 不要互相套用。v116 把它显式化，值本来就是 0。 */
constexpr UINT32 kS2crShcfgNsh = 0u << 8;
/* v116：锁外预扩容的每次调用上限（张）。按“每 2 MiB 一张 L3”估一个 2 GiB 窗口会
 * 要 1024 张（4.3 MiB 页表），那是明显过预留；一次 BO 映射的段数远小于 256。 */
constexpr UINT32 kPreGrowMaxTables = 256u;

/* P0：SMR 路由（对照 vendor DT kona-gpu.dtsi 的 <&kgsl_smmu id mask>）。
 * 4 条带 mask 的条目取代旧的 6 条 mask=0 精确匹配：
 *   {0, 0x401} → 0/1/0x400/0x401      {2, 0x400} → 2/0x402
 *   {4, 0x400} → 4/0x404             {5, 0x400} → 5/0x405
 * 旧写法把 2/0x402 与 4/0x404 完全漏掉了（MASK 位 0x400 = TBU1 选择位，硬件按
 * "比较时忽略该位"解释），于是 TBU1 上的那两条流永远匹配不到 SMR → 一访问就 abort。
 * SMR[4..5] 保持 SMR=0 / S2CR=FAULT（不匹配的流必须落到 FAULT，不能 BYPASS）。 */
struct SmrRoute {
    UINT32 id;
    UINT32 mask;
    UINT32 split_bank;   /* 0 = 永远 CB0；1 = 拆分时 CB1，否则 CB0 */
};
constexpr SmrRoute kRoutes[] = {
    {0x0u, 0x401u, 0u},
    {0x2u, 0x400u, 0u},
    {0x4u, 0x400u, 1u},
    {0x5u, 0x400u, 1u},
};
constexpr UINT32 kRouteCount = sizeof(kRoutes) / sizeof(kRoutes[0]);

UINT32 IdSizeToBits(UINT32 size)
{
    switch (size) {
    case 0: return 32;
    case 1: return 36;
    case 2: return 40;
    case 3: return 42;
    case 4: return 44;
    case 5: return 48;
    default: return 0;
    }
}

UINT32 PsCode(UINT32 bits)
{
    switch (bits) {
    case 32: return 0;
    case 36: return 1;
    case 40: return 2;
    case 42: return 3;
    case 44: return 4;
    case 48: return 5;
    default: return 0xffffffffu;
    }
}
} // namespace

A650Smmu::A650Smmu(GpuIo &io, const GpuPlatformData &data) : io_(io), data_(data)
{
    /* GAP-22 Phase 1：两个地址空间共用一块按需页表池，但各有独立根表。
     * GAP-22 Phase 2：ASID 跨 bank 全局唯一 —— kernel=2 / gmu=1 / 进程>=16。
     * Phase 1 里两个都是 1；一旦硬件忽略 SCTLR.ASIDPNE（本机实测该位读回 0），
     * 两个 bank 的 TLB 条目就无法区分，切 TTBR0 时可能命中另一 bank 的旧条目。 */
    kernel_vm_.SetPool(&pt_pool_);
    kernel_vm_.SetIdentity(0u, 2u, kSmmuCbGpu);
    gmu_vm_.SetPool(&pt_pool_);
    gmu_vm_.SetIdentity(1u, 1u, kSmmuCbGmu);
    ParseSplitBootArg();
    ParseV116BootArgs();
    /* v116：把 A/B 开关下发到两个固定地址空间。空 L3 回收**只给进程 VM 打开**
     * （见 CreateVm）：内核固定映射与共享的 L1[1] 子树必须常驻，回收它们等于让
     * 内核侧下一次访问去重走已经归还（可能已被复用）的 L3。 */
    kernel_vm_.SetLargePages(large_pages_);
    gmu_vm_.SetLargePages(large_pages_);
#ifdef DAGU_GPU_KERNEL
    /* 锁在构造时分配：Map/Unmap 可能在任意线程上下文里被调用，不能在那里做
     * 可能失败分配的懒初始化（失败的锁 = 静默无互斥）。 */
    lock_ = IOLockAlloc();
    if (!lock_) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "IOLockAlloc failed: smmu maps will not be serialized\n");
    }
#endif
}

A650Smmu::~A650Smmu()
{
#ifdef DAGU_GPU_KERNEL
    /* 先断 CB 翻译再还页表/锁：之后不再有人能进来改页表。 */
    if (started_) Stop();
#endif
    /* GAP-22 Phase 2：先放仍活跃的进程 VM（它们只归还自己的 l2_/l3_/root_，共享的
     * 内核 L2 在 kernel_vm_ 名下），再放 gmu/kernel，最后销毁池 —— 池必须是最后
     * 一个（所有 FreeTable 都要落到它身上）。页表 Free() 幂等，成员析构里的第二遍
     * 调用是空操作。 */
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (!proc_vms_[i].in_use) continue;
        ClearProcSlot(proc_vms_[i]);
    }
    live_proc_vms_ = 0;
    kernel_vm_.Free();
    gmu_vm_.Free();
    pt_pool_.Destroy();
#ifdef DAGU_GPU_KERNEL
    if (lock_) { IOLockFree(static_cast<IOLock *>(lock_)); lock_ = nullptr; }
#endif
}

/* dagu-gpu-smmu-split（缺省 1）：1 = 允许双 CB，0 = 强制单 CB0（一键回退 v111）。
 * 只有内核构建能解析 boot-arg；host 构建恒定按 1（允许）走，探针仍会决定结果。 */
VOID A650Smmu::ParseSplitBootArg()
{
#ifdef DAGU_GPU_KERNEL
    int value = 1;
    if (PE_parse_boot_argn("dagu-gpu-smmu-split", &value, sizeof(value))) {
        split_enabled_ = (value != 0);
    }
    if (!split_enabled_) {
        LOG_INFO(TAG_GPU, GPU_SMMU, "dagu-gpu-smmu-split=0: forcing single context bank CB0\n");
    }
#else
    split_enabled_ = true;
#endif
}

/* v116 A/B boot-args（缺省全 0 ⇒ 与 v115 逐位一致，0 行为回归风险）：
 *   dagu-gpu-large-pages=1 → Map 侧的 2 MiB Block 大页快路径
 *   dagu-gpu-l3-reclaim=1  → 进程 VM 的 Unmap 侧空 L3 回收
 *   dagu-gpu-actlr=1       → CB ACTLR 写 qcom,actlr=0x32B（并把 S2CR/sCR0 的 SHCFG
 *                            显式钉成 NSH，值本来相同，所以 A/B 只动 ACTLR 一个变量）
 * 真机单变量测速时一次只开一个。host 构建不解析 boot-arg（开关保持关闭），需要时
 * 用 EnableLargePages()/EnableL3Reclaim() 显式打开。 */
VOID A650Smmu::ParseV116BootArgs()
{
#ifdef DAGU_GPU_KERNEL
    int value = 0;
    if (PE_parse_boot_argn("dagu-gpu-large-pages", &value, sizeof(value))) {
        large_pages_ = (value != 0);
    }
    value = 0;
    if (PE_parse_boot_argn("dagu-gpu-l3-reclaim", &value, sizeof(value))) {
        l3_reclaim_ = (value != 0);
    }
    value = 0;
    if (PE_parse_boot_argn("dagu-gpu-actlr", &value, sizeof(value))) {
        actlr_override_ = (value != 0) ? 1u : 0u;
    }
    if (large_pages_ || l3_reclaim_ || actlr_override_) {
        LOG_INFO(TAG_GPU, GPU_SMMU,
                 "v116 ab: large_pages=%u l3_reclaim=%u actlr=0x%x\n",
                 large_pages_ ? 1u : 0u, l3_reclaim_ ? 1u : 0u,
                 actlr_override_ ? kActlrQcom : 0u);
    }
#endif
}

A650Smmu::A650Vm *A650Smmu::ResolveVm(UINT32 vm)
{
    /* fail-closed：未拆分时 GMU 侧流也落在 CB0（kernel_vm_），绝不指向 CB1。 */
    if (split_cb_ && vm == kGmuVm) return &gmu_vm_;
    /* GAP-22 Phase 2：进程 VM 必须真的存在，否则返回 nullptr（调用方按 Argument
     * 处理）。绝不把未知 vm 静默折成 kernel_vm_ —— 那会让一个已释放连接的提交
     * 悄悄落到内核地址空间里。 */
    if (vm >= kFirstProcVm) {
        ProcVmSlot *const slot = FindProcSlot(vm);
        return slot ? &slot->vm : nullptr;
    }
    return &kernel_vm_;
}

const A650Smmu::A650Vm *A650Smmu::ResolveVm(UINT32 vm) const
{
    if (split_cb_ && vm == kGmuVm) return &gmu_vm_;
    if (vm >= kFirstProcVm) {
        const ProcVmSlot *const slot = FindProcSlot(vm);
        return slot ? &slot->vm : nullptr;
    }
    return &kernel_vm_;
}

A650Smmu::ProcVmSlot *A650Smmu::FindProcSlot(UINT32 vm_id)
{
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (proc_vms_[i].in_use && proc_vms_[i].vm_id == vm_id) return &proc_vms_[i];
    }
    return nullptr;
}

const A650Smmu::ProcVmSlot *A650Smmu::FindProcSlot(UINT32 vm_id) const
{
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (proc_vms_[i].in_use && proc_vms_[i].vm_id == vm_id) return &proc_vms_[i];
    }
    return nullptr;
}

VOID A650Smmu::ClearProcSlot(ProcVmSlot &slot)
{
    /* vm.Free() 幂等：只归还本表自有的 l2_/l3_/root_（共享内核 L2 不在其中）。 */
    slot.vm.Free();
    slot.in_use = false;
    slot.vm_id = 0;
    slot.asid = 0;
    slot.pid = 0;
    for (UINT32 i = 0; i < (UINT32)sizeof(slot.comm); i++) slot.comm[i] = '\0';
}

UINT64 A650Smmu::VmTtbr0ForTest(UINT32 vm) const
{
    const A650Vm *const target = ResolveVm(vm);
    return target ? target->Ttbr0() : 0ull;
}

#ifndef DAGU_GPU_KERNEL
UINT64 A650Smmu::VmRootEntryForTest(UINT32 vm, UINT32 index) const
{
    const A650Vm *const target = ResolveVm(vm);
    if (!target || !target->Root() || index >= 512u) return 0ull;
    return target->Root()[index];
}

UINT32 A650Smmu::VmAsidForTest(UINT32 vm) const
{
    const A650Vm *const target = ResolveVm(vm);
    return target ? (UINT32)target->Asid() : 0u;
}
#endif

/* ---- v116：CP 环内切表（CP_SMMU_TABLE_UPDATE = 0x53）的只读/回读接口 --------
 * 这 5 个全部**只读或只改软件状态**：任何一个都不会写 SMMU MMIO，所以可以在 CP 侧
 * 持有 dispatch_lock_ 的路径上、或在任意诊断路径上调用。 */

/* vm 的完整 64 位 TTBR0 = ASID[63:48] | L1 PA[47:0]。
 *   - 进程 VM：ResolveVm 会校验槽位 in_use 且 vm_id 匹配（槽位被复用 ⇒ 0）；
 *   - 根表未建（RootPa == 0）：只回 ASID 的值写进 CB 等于让硬件从物理 0 走表，
 *     所以一律按“无效”返回 0（fail-closed，调用方据此拒绝切表）。 */
UINT64 A650Smmu::VmTtbr0(UINT32 vm) const
{
    const A650Vm *const target = ResolveVm(vm);
    if (!target || !target->RootPa()) return 0ull;
    return ((UINT64)target->Asid() << 48) | (target->RootPa() & 0x0000ffffffffffffull);
}

UINT32 A650Smmu::VmAsid(UINT32 vm) const
{
    const A650Vm *const target = ResolveVm(vm);
    return target ? (UINT32)target->Asid() : 0u;
}

/* 硬件 CB0.TTBR0 的实时回读（lo @0x20 / hi @0x24）。ProbeCpTableSwitch 用它证明
 * “CP 在环内写的值真的落到硬件上”。未 Start 时 CB0 是上电/固件残留值，按 0 返回。 */
UINT64 A650Smmu::ReadCbTtbr0() const
{
    if (!started_) return 0ull;
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    /* GpuIo::Read 是非 const 虚函数（接口如此），这里只做一次只读 MMIO，不改变任何
     * 状态，所以 const_cast 是安全的、并且只在就地使用。 */
    GpuIo &io = const_cast<GpuIo &>(io_);
    const UINT64 lo = (UINT64)io.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
    const UINT64 hi = (UINT64)io.Read(Window::Smmu, cb0 + kCbTtbr0Hi);
    return (hi << 32) | lo;
}

/* CP 在环内切表后同步**软件**记录：CP 已经把 CB0.TTBR0 写过去了，这里再写一次 MMIO
 * 反而会把在途工作的翻译窗口打断，所以只更新 active_cb0_vm_（DumpActiveFault /
 * ActiveVm() 的归因靠它）。校验在 lock_ 内做，避免与 DestroyVm 的槽位回收错位。 */
VOID A650Smmu::NoteActiveVm(UINT32 vm)
{
    if (vm != kKernelVm && vm < kFirstProcVm) {
        /* kGmuVm 是 CB1 的地址空间：CB0 的“当前活跃 VM”与它无关，静默拒绝比把
         * active_cb0_vm_ 指到 CB1 更安全（否则 DumpActiveFault 会归因到错误的表）。
         * 用 WARN 而不是 ERROR：这不是故障，只是调用方问错了对象。 */
        LOG_WARN(TAG_GPU, GPU_SMMU,
                 "note active vm ignored: vm=%u is not a CB0 address space\n", vm);
        return;
    }
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const BOOL known = ResolveVm(vm) != nullptr;
    if (known) __atomic_store_n(&active_cb0_vm_, vm, __ATOMIC_RELEASE);
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    if (!known) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "note active vm refused: vm=%u does not exist\n", vm);
        return;
    }
    LOG_DEBUG(TAG_GPU, GPU_SMMU,
              "note active vm=%u (software sync after CP in-ring table switch)\n", vm);
}

/* 遥测汇总：block / 空表回收是**每张页表**的计数器（内核 + GMU + 每个进程 VM），
 * TLBI 次数是本对象自己的。SmmuStats 是诊断调用（不在热路径），O(64) 汇总可以接受。 */
VOID A650Smmu::SmmuStats(UINT64 *large_maps, UINT64 *l3_reclaimed,
                         UINT64 *tlbi_val, UINT64 *tlbi_asid) const
{
    UINT64 maps = kernel_vm_.LargeMapCount() + gmu_vm_.LargeMapCount();
    UINT64 reclaimed = kernel_vm_.ReclaimedL3Count() + gmu_vm_.ReclaimedL3Count();
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (!proc_vms_[i].in_use) continue;
        maps += proc_vms_[i].vm.LargeMapCount();
        reclaimed += proc_vms_[i].vm.ReclaimedL3Count();
    }
    if (large_maps) *large_maps = maps;
    if (l3_reclaimed) *l3_reclaimed = reclaimed;
    if (tlbi_val) *tlbi_val = __atomic_load_n(&tlbi_val_, __ATOMIC_RELAXED);
    if (tlbi_asid) *tlbi_asid = __atomic_load_n(&tlbi_asid_, __ATOMIC_RELAXED);
}

/* v116：编程式 A/B 开关（boot-arg 之外的入口，host 单测/调试直接可用）。
 * 只影响**之后**新建的映射：已经是 4 KiB 叶子的页不会迁移成 Block，反过来也一样；
 * 两种描述符在 Unmap/Describe 里都被正确识别，所以混合树是合法的。 */
VOID A650Smmu::EnableLargePages(BOOL on)
{
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    large_pages_ = on;
    kernel_vm_.SetLargePages(on);
    gmu_vm_.SetLargePages(on);
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (proc_vms_[i].in_use) proc_vms_[i].vm.SetLargePages(on);
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    LOG_INFO(TAG_GPU, GPU_SMMU, "v116: 2MiB block pages %s\n", on ? "enabled" : "disabled");
}

/* 空 L3 回收**只对进程 VM** 打开：内核固定映射（SQE/ring/memptrs/scratch/内核 BO 窗）
 * 与共享的 L1[1] 子树是所有 ASID 的公共依赖，回收它们必然踩到正在用它们的 ASID。 */
VOID A650Smmu::EnableL3Reclaim(BOOL on)
{
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    l3_reclaim_ = on;
    kernel_vm_.SetReclaimEmptyL3(false);
    gmu_vm_.SetReclaimEmptyL3(false);
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (proc_vms_[i].in_use) proc_vms_[i].vm.SetReclaimEmptyL3(on);
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    LOG_INFO(TAG_GPU, GPU_SMMU, "v116: empty-L3 reclaim %s (process VMs only)\n",
             on ? "enabled" : "disabled");
}

/* v116：锁外预扩容。调用点全部在 A650Smmu::lock_ **之外**（页表 Init/Map 之前），
 * 所以这里可以安全地做可能睡眠的 IOMallocContiguous（见 A650PtPool::EnsureCapacity）。
 * 估算刻意取上界（每 2 MiB 段一张 L3 + L2/root 余量）并截断到 kPreGrowMaxTables：
 * 估多不估少，多出来的 chunk 会被后续映射用掉（不会泄漏），估少则退回锁内分配。 */
VOID A650Smmu::PreGrowPtPool(BYTES bytes)
{
    if (!bytes) return;
    const UINT64 blocks = ((UINT64)bytes + 0x1fffffull) >> 21;
    UINT64 need = blocks + 2ull;
    if (need > (UINT64)kPreGrowMaxTables) need = (UINT64)kPreGrowMaxTables;
    (void)pt_pool_.EnsureCapacity((UINT32)need);
}

UINT32 A650Smmu::VtcrFromId2(UINT32 id2)
{
    const UINT32 ias = IdSizeToBits((id2 >> 0) & 0xf);
    const UINT32 oas = IdSizeToBits((id2 >> 4) & 0xf);
    const UINT32 ps = PsCode(oas);
    if (!ias || !oas || ps == 0xffffffffu) return 0;
    /* RES1 | SH_IS(3)<<12 | ORGN_WBWA(1)<<10 | IRGN_WBWA(1)<<8 | TG0_4K |
     * PS<<16 | (64-ias)<<0 | SL0(1)<<6（3 levels, 4K）。 */
    return (1u << 31) | (3u << 12) | (1u << 10) | (1u << 8) |
           (ps << 16) | ((64u - ias) & 0x3fu) | (1u << 6);
}

Result A650Smmu::Probe(const GpuPlatformData &data)
{
    if (!data.base[(UINT32)Window::Smmu] || !data.bytes[(UINT32)Window::Smmu]) {
        return Result::Argument;
    }
    /* Keep the probe side-effect free: ID registers are read in Start(), after
     * the CX/GDSC power stage (M2). */
    return Result::Ok;
}

/* ---- CB1 清态 ------------------------------------------------------------- */
VOID A650Smmu::ClearCb1()
{
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Lo, 0u);
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Hi, 0u);
    io_.Write(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu), 0u);
    io_.Write(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu), 0u);
    io_.Barrier();
}

/* 硬件探针：CB1 到底能不能写、ASID 到底几位。
 *
 * 目的：这台 SMMU 的 ID1.NUMCB 是否真的 >= 2、CB1 的寄存器块是否被固件/安全
 * 世界锁住、ASID 是 8 位还是 16 位 —— 这三件事**不能**从 DT 里读出来，只能试写
 * 再回读。探针必须是幂等的、失败不致命（fail-closed 回退单 CB0），且结束时
 * CB1 的 TTBR0 恢复 0（此时 CB1.SCTLR.M=0，CB1 不翻译任何东西）。 */
Result A650Smmu::ProbeCb1AndAsid()
{
    asid_bits_ = 0;
    const UINT32 id1 = io_.Read(Window::Smmu, kSmmuId1);
    num_cb_ = id1 & kSmmuId1NumcbMask;
    if (num_cb_ < 2u) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "cb1 probe: ID1=0x%x NUMCB=%u < 2, no second context bank\n",
                  id1, num_cb_);
        return Result::SmmuFailed;
    }

    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    io_.Write(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu), kCbarStage1Bypass);
    io_.Write(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu), kCba2rVa64);
    io_.Barrier();
    const UINT32 cbar_rb = io_.Read(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu));
    const UINT32 cba2r_rb = io_.Read(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu));
    if (cbar_rb != kCbarStage1Bypass || (cba2r_rb & kCba2rVa64) != kCba2rVa64) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "cb1 probe: CBAR/CBA2R not writable (cbar=0x%x want=0x%x cba2r=0x%x want&1)\n",
                  cbar_rb, kCbarStage1Bypass, cba2r_rb);
        ClearCb1();
        return Result::SmmuFailed;
    }

    io_.Write(Window::Smmu, cb1 + kCbTcr2, kTcr2Asid16Ps36);
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Lo, (UINT32)kProbeTtbr0);
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Hi, (UINT32)(kProbeTtbr0 >> 32));
    io_.Barrier();
    const UINT64 ttbr0_rb = ((UINT64)io_.Read(Window::Smmu, cb1 + kCbTtbr0Hi) << 32) |
                            (UINT64)io_.Read(Window::Smmu, cb1 + kCbTtbr0Lo);
    if ((ttbr0_rb & 0xffffffffull) != kProbePa) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "cb1 probe: TTBR0 readback 0x%llx lost the PA (want low=0x%llx)\n",
                  (unsigned long long)ttbr0_rb, (unsigned long long)kProbePa);
        ClearCb1();
        return Result::SmmuFailed;
    }
    const UINT32 asid_rb = (UINT32)((ttbr0_rb >> 48) & 0xffffu);
    if (asid_rb == (UINT32)kProbeAsid) {
        asid_bits_ = 16;
    } else if ((asid_rb & 0xffu) == (UINT32)(kProbeAsid & 0xffu)) {
        asid_bits_ = 8;
    } else {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "cb1 probe: ASID readback 0x%x matches neither 16 nor 8 bit\n",
                  asid_rb);
        ClearCb1();
        return Result::SmmuFailed;
    }
    /* 探针结束恢复干净状态：CB1.TTBR0=0（SCTLR.M 仍为 0，CB1 不翻译）。 */
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Lo, 0u);
    io_.Write(Window::Smmu, cb1 + kCbTtbr0Hi, 0u);
    io_.Barrier();
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "cb1 probe ok: num_cb=%u cbar=0x%x cba2r=0x%x asid_width=%u-bit\n",
              num_cb_, cbar_rb, cba2r_rb, asid_bits_);
    return Result::Ok;
}

Result A650Smmu::Start()
{
    if (!data_.base[(UINT32)Window::Smmu]) return Result::Argument;

    /* 幂等保护：GpuDevice::StartEngine() 会二次调 Start()。此时 GMU CB1 与全局
     * sCR0 都已经在跑，再拍一次 reset + sACR.CACHE_LOCK 会打断 GMU。 */
    if (started_ && context_ready_) {
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "start: already up (split=%u), nothing to do\n",
                  (UINT32)split_cb_);
        return Result::Ok;
    }

    const UINT32 id0 = io_.Read(Window::Smmu, kSmmuId0);
    const UINT32 id1 = io_.Read(Window::Smmu, kSmmuId1);
    const UINT32 id2 = io_.Read(Window::Smmu, kSmmuId2);
    num_cb_ = id1 & kSmmuId1NumcbMask;
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "ID0=0x%x ID1=0x%x ID2=0x%x (NUMCB=%u)\n", id0, id1, id2, num_cb_);

    UINT32 acr = io_.Read(Window::Smmu, kSmmuSAcr);
    acr &= ~kSmmuAcrCacheLock;
    io_.Write(Window::Smmu, kSmmuSAcr, acr);
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "sACR=0x%x (CACHE_LOCK cleared)\n", acr);

    /* Linux arm_smmu_device_reset: clear GFSR, TLBIALLH/NSNH before sCR0. */
    const UINT32 gfsr = io_.Read(Window::Smmu, kSmmuGfsr);
    io_.Write(Window::Smmu, kSmmuGfsr, gfsr);
    io_.Write(Window::Smmu, kSmmuTlbiallH, 1u);
    io_.Write(Window::Smmu, kSmmuTlbiallNsnh, 1u);
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "reset gfsr=0x%x tlbiall\n", gfsr);

    UINT32 scr0 = io_.Read(Window::Smmu, kSmmuSCr0);
    scr0 |= (kSmmuScr0Gfre | kSmmuScr0Gfie | kSmmuScr0GcfgFre | kSmmuScr0GcfgFie);
    scr0 |= (kSmmuScr0VmidPne | kSmmuScr0Ptm);
    scr0 &= ~kSmmuScr0ClientPd;
    scr0 &= ~kSmmuScr0Fb;
    scr0 &= ~kSmmuScr0BsuMask;
    /* v116：sCR0.SHCFG = NSH（0b11）。`dagu-gpu-actlr=1` 的 A/B 也**不改**这一条 ——
     * 它本来就是 NSH，单变量 A/B 只允许动 CB ACTLR 一个变量（见 ParseV116BootArgs）。 */
    scr0 &= ~kSmmuScr0ShcfgMask;
    scr0 |= kSmmuScr0ShcfgNsh;
    io_.Write(Window::Smmu, kSmmuSCr0, scr0);
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "sCR0 wrote=0x%x read=0x%x\n", scr0, io_.Read(Window::Smmu, kSmmuSCr0));

    started_ = true;
    split_cb_ = false;
    asid_bits_ = 0;

    /* 双 CB 拆分只在硬件探针通过时启用；任何一项失败都 fail-closed 回退单 CB0。 */
    if (split_enabled_) {
        const Result probed = ProbeCb1AndAsid();
        if (probed == Result::Ok) {
            split_cb_ = true;
            LOG_INFO(TAG_GPU, GPU_SMMU, "cb1 probe ok: num_cb=%u cbar=0x%x cba2r=0x%x asid_width=%u-bit\n",
                     num_cb_, io_.Read(Window::Smmu, SmmuCbarOffset(kSmmuCbGmu)),
                     io_.Read(Window::Smmu, SmmuCba2rOffset(kSmmuCbGmu)), asid_bits_);
        } else {
            /* 绝不写任何 cbndx=1 路由：InitContext 会按 split_cb_==false 走单 CB0，
             * 与 v111 逐条等价。 */
            split_cb_ = false;
            LOG_ERROR(TAG_GPU, GPU_SMMU,
                      "cb1 probe failed (%s): falling back to single CB0 (v111 behavior)\n",
                      ResultName(probed));
        }
    } else {
        LOG_INFO(TAG_GPU, GPU_SMMU, "smmu split disabled by boot-arg: single CB0\n");
    }
    return Result::Ok;
}

Result A650Smmu::Map(UINT64 iova, UINT64 pa, BYTES bytes)
{
    return MapWithBits(kKernelVm, iova, pa, bytes, A650SmmuPageTable::kLeafPriv);
}

Result A650Smmu::MapUnpriv(UINT64 iova, UINT64 pa, BYTES bytes)
{
    return MapWithBits(kKernelVm, iova, pa, bytes, A650SmmuPageTable::kLeafUnpriv);
}

Result A650Smmu::MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                                UINT32 writeback, UINT32 shareability)
{
    return MapUnprivAttrsVm(kKernelVm, iova, pa, bytes, writeback, shareability);
}

Result A650Smmu::MapVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes)
{
    return MapWithBits(vm, iova, pa, bytes, A650SmmuPageTable::kLeafPriv);
}

Result A650Smmu::MapUnprivAttrsVm(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes,
                                  UINT32 writeback, UINT32 shareability)
{
    /* 参数域由 A650BoArena::Map 校验过（wb∈{0,1}、share∈{2,3}），这里再夹一
     * 次掩码：shareability 直接进 SH[9:8]，超界会把叶子写成非法编码。 */
    const UINT64 leaf = A650SmmuPageTable::LeafUnprivFor(writeback ? 1u : 0u, shareability & 3u);
    return MapWithBits(vm, iova, pa, bytes, leaf);
}

Result A650Smmu::MapWithBits(UINT32 vm, UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits)
{
    TRACE_SPAN_BEGIN(tMap);
    if (!started_) return Result::Argument;
    A650Vm *const target = ResolveVm(vm);
    if (!target) {
        /* 未知/已销毁的进程 VM：绝不能退回 kernel_vm_ 把用户 BO 映进内核地址空间。 */
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "map refused: vm=%u does not exist (live=%u)\n", vm, live_proc_vms_);
        TRACE_SPAN_END(tMap, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return Result::Argument;
    }
    /* 页表（含按需 chunk）在进入临界区之前备好：锁内只有内存写 + MMIO。 */
    /* v116：先把池扩到本次映射的上界（锁外，允许睡眠），锁内的 AllocTable 于是退化成
     * 纯 O(1) 弹栈 —— 不会在 lock_ 里做 IOMallocContiguous。 */
    PreGrowPtPool(bytes);
    Result r = target->Init();
    if (r != Result::Ok) {
        TRACE_SPAN_END(tMap, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return r;
    }

    /* F2/F3：页表写 + CB TLBI 必须在同一个临界区。否则两个客户端线程的
     * “写叶子 → 刷 TLB” 会交错：A 写完叶子、B 的旧条目还在 TLB 里，B 那一侧
     * 依然命中旧表结果；反过来 B 的 TLBI 也会把 A 刚写完的条目当旧值丢掉。
     * 锁内**只有**内存写与 MMIO 读写。 */
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    /* P0：overwrote 由页表在**写叶子之前**判定（原 PTE 的 valid 两位非 0）。
     * 全新映射 ⇒ 不需要 TLBI（ARM SMMUv2 不缓存"未映射"的走表结果，io-pgtable /
     * ArmSmmu4KLive.c:486-488 同一口径）；覆盖了有效叶子 ⇒ 必须失效。 */
    BOOL overwrote = false;
    r = target->Map(iova, pa, bytes, leaf_bits, &overwrote);
    if (r != Result::Ok) {
        unlock();
        TRACE_SPAN_END(tMap, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return r;
    }

    /* 映射要在 SCTLR 使能之后也安全：SMMU 的 walk 是 Non-Cacheable，而新建的
     * L2/L3 与叶子是 CPU 用可缓存 VA 写的。若不做 clean + TLBI，walk 可能读到
     * 0 或旧值（CP 的三块就是在 InitContext 之后才映射的）。
     * 启用前的映射也走这里，等于多做一次，可接受。 */
    if (context_ready_) {
        const Result flushed = target->Flush();
        if (flushed != Result::Ok) { unlock(); return flushed; }
        /* ARM_SMMU_CB_S1_TLBIALL = CB+0x618 —— 之前写成 cb+0x18 是个空地址，
         * TLBI 从未执行过，导致映射变更后硬件一直用缓存的旧走表结果。 */
        /* P0 TLBI 策略（两级判据）：
         *  ① 新映射（!overwrote）**免 TLBI**：SMMUv2 不做负缓存，硬件从未见过这段
         *     iova 的有效翻译，刚写进去的叶子下一次走表就会读到；
         *  ② 需要失效时按 VM 分档：
         *     内核（CB0）：L1[1] 内核子树被**所有**进程 ASID 共享 ⇒ TLBIALL；
         *     GMU （CB1）：它自己的 bank，TLBIALL 只影响 CB1 ⇒ TLBIALL；
         *     进程（CB0）：**只发 TLBIASID**，绝不用 TLBIALL（那会把另外 63 个
         *     进程的走表结果一起作废）。 */
        if (vm < kFirstProcVm || overwrote) {
            if (vm >= kFirstProcVm) {
                TlbiAsidBank(kSmmuCbGpu, target->Asid());
            } else {
                TlbiAllBank(target->Bank());
            }
        }
    }
#if DAGU_COMPILE_LOG_V
    /* P0：三段描述符回读**只在 V 级别打开时**做。旧实现无条件在锁内调
     * target->Describe()，等于每次映射都多走一遍页表（含两次 L3 查找），而结果
     * 只进一条被编译掉的 LOG_VERBOSE。 */
    UINT64 dl1 = 0, dl2 = 0, dl3 = 0;
    const UINT64 root_pa = target->RootPa();
    const UINT64 *root = target->Root();
    const UINT64 root0 = root ? root[0] : 0;
    (void)target->Describe(iova, &dl1, &dl2, &dl3);
#endif
    unlock();
#if DAGU_COMPILE_LOG_V
    LOG_VERBOSE(TAG_GPU, GPU_SMMU,
                "map vm=%u bank=%u iova=0x%llx leaf=0x%llx root_pa=0x%llx root[0]=0x%llx "
                "l1=0x%llx l2=0x%llx l3=0x%llx\n",
                vm, target->Bank(), (unsigned long long)iova, (unsigned long long)leaf_bits,
                (unsigned long long)root_pa,
                (unsigned long long)root0, (unsigned long long)dl1,
                (unsigned long long)dl2, (unsigned long long)dl3);
#else
    LOG_VERBOSE(TAG_GPU, GPU_SMMU, "map vm=%u bank=%u iova=0x%llx bytes=0x%llx overwrote=%u\n",
                vm, target->Bank(), (unsigned long long)iova, (unsigned long long)bytes,
                overwrote ? 1u : 0u);
#endif
    TRACE_SPAN_END(tMap, TAG_GPU, GPU_SMMU, kEvSmmuMap, (UINT64)bytes);
    return Result::Ok;
}

/* P0：批量多段映射（一个 BO 的 N 个物理连续段，IOVA 上紧邻）。
 *
 * 与"逐段调 MapUnprivAttrsVm"的区别全在临界区粒度上：
 *   旧路径：每段 = 一次 target->Init() + 一次 lock_ 进出 + 一次 TLBI + 一次 sync；
 *   新路径：N 段 = 一次 lock_，**一次**TLBI（只有真的需要时才发）。
 * 一个 32 段的大 BO 因此从 32 次 TLBI（每次都要等 TLBSTATUS 落 0）降到最多 1 次 ——
 * 这是 BoMap 热路径上最贵的一段。
 *
 * 失败语义与 GpuSmmu::MapExtentsVm 的默认实现完全一致：整段区间
 * [iova, iova+off+seg.bytes) 全部撤销，绝不留下指向已释放物理页的有效叶子。
 * 回滚**在锁内**做（页表写与随后的 TLBI 必须同临界区），TLBI 也在锁内。 */
Result A650Smmu::MapExtentsVm(UINT32 vm, UINT64 iova, const SmmuExtent *extents,
                              UINT32 count, UINT32 writeback, UINT32 shareability)
{
    TRACE_SPAN_BEGIN(tMapExt);
    if (!extents || !count) {
        TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return Result::Argument;
    }
    if (!started_) {
        TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return Result::Argument;
    }
    /* ---- 参数域：iova/PA/长度都要页对齐，且总长不得回绕 ----
     * 总长回绕（Σbytes 或 iova+Σbytes 溢出 64 位）会让 Map 的 last_key 计算跑偏，
     * 写进完全不相干的 2 MiB 块。这里一次性拒绝，比到页表里再发现好。 */
    if (iova & (UINT64)kSmmuPageMask) {
        TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return Result::Argument;
    }
    UINT64 total = 0;
    for (UINT32 i = 0; i < count; i++) {
        const SmmuExtent &seg = extents[i];
        if (!seg.bytes || (seg.bytes & kSmmuPageMask) || (seg.pa & (UINT64)kSmmuPageMask)) {
            TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
            return Result::Argument;
        }
        const UINT64 prev = total;
        total += (UINT64)seg.bytes;
        if (total < prev || iova + total < iova) {
            LOG_ERROR(TAG_GPU, GPU_SMMU,
                      "map extents refused: range overflow (vm=%u iova=0x%llx seg=%u/%u)\n",
                      vm, (unsigned long long)iova, i, count);
            TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
            return Result::Argument;
        }
    }

    A650Vm *const target = ResolveVm(vm);
    if (!target) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "map extents refused: vm=%u does not exist (live=%u)\n", vm, live_proc_vms_);
        TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return Result::Argument;
    }
    /* 页表（含按需 chunk）在进入临界区之前备好：锁内只有内存写 + MMIO。 */
    /* v116：按总长预扩容（锁外），见 PreGrowPtPool。 */
    PreGrowPtPool((BYTES)total);
    Result r = target->Init();
    if (r != Result::Ok) {
        TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
        return r;
    }
    const UINT64 leaf = A650SmmuPageTable::LeafUnprivFor(writeback ? 1u : 0u,
                                                        shareability & 3u);
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    UINT64 off = 0;
    BOOL overwrote = false;
    for (UINT32 i = 0; i < count; i++) {
        BOOL seg_overwrote = false;
        r = target->Map(iova + off, extents[i].pa, extents[i].bytes, leaf, &seg_overwrote);
        if (r != Result::Ok) {
            /* 回滚整个 [iova, iova+off+seg.bytes)：失败段内部可能已经写进了前几页
             * 叶子（Map 只在"建表"阶段失败时是原子的），只撤 [iova, iova+off) 会
             * 留下指向已释放物理页的有效 PTE（页表级 UAF）。 */
            const UINT64 rollback = off + (UINT64)extents[i].bytes;
            (void)target->Unmap(iova, (BYTES)rollback);
            /* 回滚里的 Unmap 可能动过 2 MiB Block；本路径下面**无条件**发一次
             * TLBIASID/TLBIALL，所以把那个标记消费掉，免得污染下一次 UnmapVm
             * （让它白白降级成 TLBIASID）。 */
            (void)target->TakeBlockUnmapFlag();
            if (context_ready_) {
                (void)target->Flush();
                if (vm >= kFirstProcVm) {
                    TlbiAsidBank(kSmmuCbGpu, target->Asid());
                } else {
                    TlbiAllBank(target->Bank());
                }
                /* v116：回滚里的 Unmap 也可能把某些 L3 清空并解链 —— 同样必须等
                 * TLBI + TLBSYNC 之后再还池。 */
                (void)target->DrainRetiredL3();
            }
            unlock();
            LOG_ERROR(TAG_GPU, GPU_SMMU,
                      "map extents failed: vm=%u iova=0x%llx seg=%u/%u pa=0x%llx bytes=0x%x "
                      "mapped=0x%llx (rolled back 0x%llx)\n",
                      vm, (unsigned long long)iova, i, count,
                      (unsigned long long)extents[i].pa, extents[i].bytes,
                      (unsigned long long)off, (unsigned long long)rollback);
            TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, 0u);
            return r;
        }
        if (seg_overwrote) overwrote = true;
        off += (UINT64)extents[i].bytes;
    }

    /* 一次 TLBI：只有"存在覆盖有效叶子的段"或"内核/GMU 地址空间"才发。
     * 进程 VM 的全新批量映射 = 0 次 TLBI + 0 次同步等待。 */
    if (context_ready_) {
        (void)target->Flush();
        if (vm < kFirstProcVm || overwrote) {
            if (vm >= kFirstProcVm) {
                TlbiAsidBank(kSmmuCbGpu, target->Asid());
            } else {
                TlbiAllBank(target->Bank());
            }
        }
    }
    const UINT32 bank = target->Bank();
    const UINT32 asid = (UINT32)target->Asid();
    unlock();
    LOG_VERBOSE(TAG_GPU, GPU_SMMU,
                "map extents vm=%u bank=%u asid=%u iova=0x%llx segs=%u total=0x%llx "
                "overwrote=%u leaf=0x%llx\n",
                vm, bank, asid, (unsigned long long)iova, count, (unsigned long long)total,
                overwrote ? 1u : 0u, (unsigned long long)leaf);
    TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_SMMU, kEvSmmuMap, total);
    return Result::Ok;
}

VOID A650Smmu::Unmap(UINT64 iova, BYTES bytes)
{
    UnmapVm(kKernelVm, iova, bytes);
}

VOID A650Smmu::UnmapVm(UINT32 vm, UINT64 iova, BYTES bytes)
{
    if (!started_ || !bytes) return;
    A650Vm *const target = ResolveVm(vm);
    if (!target) return;
    TRACE_SPAN_BEGIN(tUnmap);
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };
    if (target->Unmap(iova, bytes) != Result::Ok) {
        unlock();
        TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_SMMU, kEvSmmuUnmap, 0u);
        return;
    }
    /* v116：这次 Unmap 是否动过 2 MiB Block（整块清或部分拆）。标记在页表里由 Unmap
     * 置位、这里读后清零，只在本临界区内有效。 */
    const BOOL block_unmapped = target->TakeBlockUnmapFlag();
    UINT32 reclaimed = 0;
    if (context_ready_) {
        /* 与 MapWithBits 相同的两条要求：页表要 clean 到 PoC，硬件缓存要走表结果作废。 */
        /* P0 TLBI 策略（撤销方向**必须**失效，没有"新映射"那种免单）：
         *   进程 VM（CB0）：<= 512 页时用 VA 级 TLBIVAL 逐页精确失效（只丢这一个
         *     进程的这几页），否则一次 TLBIASID；
         *   内核/GMU：TLBIALL（内核子树被所有 ASID 共享，GMU 是独立 bank）。 */
        if (target->Flush() == Result::Ok) {
            if (vm >= kFirstProcVm) {
                const UINT64 pages = ((UINT64)bytes + kSmmuPageMask) >> 12;
                /* v116：动过 2 MiB Block 时**一律**走一次 TLBIASID。Block 的翻译覆盖面
                 * 是 2 MiB，逐页 TLBIVAL 不足以保证干净（简单可靠优先，一次 ASID 失效
                 * 的代价远小于残留一条 2 MiB 的旧翻译）。 */
                if (!block_unmapped && pages <= (UINT64)kTlbiVaMaxPages) {
                    TlbiVaRangeBank(kSmmuCbGpu, target->Asid(), iova, bytes);
                } else {
                    TlbiAsidBank(kSmmuCbGpu, target->Asid());
                }
            } else {
                TlbiAllBank(target->Bank());
            }
        }
        /* v116：解链的空 L3 **只有**在 TLBI + TLBSYNC 之后才允许还池（UAF 红线）。
         * 上面三条分支都以 TlbiSyncBank 结束，走到这里硬件已不再引用这些表。 */
        reclaimed = target->DrainRetiredL3();
    }
    unlock();
    LOG_VERBOSE(TAG_GPU, GPU_SMMU,
                "unmap vm=%u bank=%u iova=0x%llx bytes=0x%llx block=%u reclaimed=%u\n",
                vm, target->Bank(), (unsigned long long)iova, (unsigned long long)bytes,
                block_unmapped ? 1u : 0u, reclaimed);
    TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_SMMU, kEvSmmuUnmap, (UINT64)bytes);
}

VOID A650Smmu::Stop()
{
    if (!started_) return;
    io_.Write(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbSctlr, 0u);   /* CB0 SCTLR.M=0 */
    if (split_cb_) {
        io_.Write(Window::Smmu, SmmuCbOffset(kSmmuCbGmu) + kCbSctlr, 0u); /* CB1 SCTLR.M=0 */
    }
    io_.Barrier();
    started_ = false;
    context_ready_ = false;
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "translation disabled (cb0%u)\n", split_cb_ ? 1u : 0u);
}

Result A650Smmu::Describe(UINT64 iova, UINT64 *leaf)
{
    return DescribeVm(kKernelVm, iova, leaf);
}

Result A650Smmu::DescribeVm(UINT32 vm, UINT64 iova, UINT64 *leaf)
{
    if (!leaf) return Result::Argument;
    *leaf = 0;
    const A650Vm *target = ResolveVm(vm);
    if (!target) return Result::Argument;
    /* GAP-22 Phase 2：进程表只拥有用户窗（L1[2..3]）。低于 0x80000000 的地址落在
     * 共享内核子树上（root_[1] 指向 kernel_vm_ 的 L2），本表 l2_[] 里没有那一项，
     * 自己走表只会得到 l2=0 的假“未映射”—— 必须委托给 kernel_vm_。 */
    const BOOL delegated =
        (target != &kernel_vm_ && target->HasSharedL1((UINT32)((iova >> 30) & 0x1ff))) ? true : false;
    if (delegated) target = &kernel_vm_;
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    const Result r = target->Describe(iova, &l1, &l2, &l3);
    *leaf = l3;
    /* 把三级链路一起打出来：哪一级是 0，就是哪一级没写/没挂接。 */
    LOG_DEBUG(TAG_GPU, GPU_SMMU,
              "describe vm=%u bank=%u 0x%llx (shared_l1=%u): root_pa=0x%llx l1=0x%llx l2=0x%llx l3=0x%llx\n",
              vm, target->Bank(), (unsigned long long)iova, delegated ? 1u : 0u,
              (unsigned long long)target->RootPa(),
              (unsigned long long)l1, (unsigned long long)l2, (unsigned long long)l3);
    {
        UINT64 w[9] = {0};
        const UINT64 base = (iova & ~0xfffull) & ~0x1ff000ull;   /* 该 L3 覆盖的 2MB 基址 */
        (void)target->DumpL3Range(iova, 0, 9, w);
        const UINT64 *rp = target->Root();
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "root ptr=%p pa=0x%llx [0]=0x%llx [1]=0x%llx [2]=0x%llx [0x1fe]=0x%llx\n",
                  (const void *)rp, (unsigned long long)target->RootPa(),
                  (unsigned long long)(rp ? rp[0] : 0),
                  (unsigned long long)(rp ? rp[1] : 0),
                  (unsigned long long)(rp ? rp[2] : 0),
                  (unsigned long long)(rp ? rp[0x1fe] : 0));
        LOG_DEBUG(TAG_GPU, GPU_SMMU,
                  "l3[0..8] of %llx: %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                  (unsigned long long)base,
                  (unsigned long long)w[0], (unsigned long long)w[1],
                  (unsigned long long)w[2], (unsigned long long)w[3],
                  (unsigned long long)w[4], (unsigned long long)w[5],
                  (unsigned long long)w[6], (unsigned long long)w[7],
                  (unsigned long long)w[8]);
    }
    return r;
}

/* CB(n) 局部 TLBIALL + TLBSYNC（无锁）。TLBIALL 是“本上下文全部”失效，与 ASID 无关。
 * 调用约束：
 *   - InitContext/ProgramBank 里调用：此时 context_ready_ 尚未置位，不可能有并发
 *     Map/Unmap；
 *   - Map/Unmap 里已在调用方持有的临界区里调用，**不要**在这里再取锁
 *     （非递归 IOLock 会自死锁）。 */
/* TLBSYNC + TLBSTATUS.SACTIVE 轮询（P0：先紧循环、后睡眠）。
 *
 * 旧实现每轮都是 "读 TLBSTATUS → 未落 0 → DelayUs(10)"：SMMU-500 上一次局部失效
 * 通常几个总线周期就完成，第一次读就已经是 0，可代码仍然先睡 10 us。一秒钟几千笔
 * BO 映射时这就是秒级的白等。现在：
 *   ① 先做 kTlbiSpinTries(=32) 次**纯直读**（不睡眠），实测绝大多数失效在这里就完成；
 *   ② 仍未落 0 才进入 DelayUs(10) 的退避轮（预算与旧实现同量级：100 轮 = 1 ms）。
 * **无锁**：调用方已持有 A650Smmu::lock_ 或在 InitContext/ProgramBank 的独占路径上。 */
VOID A650Smmu::TlbiSyncBank(UINT32 bank, UINT32 *status_out)
{
    const UINT32 cb = SmmuCbOffset(bank);
    io_.Write(Window::Smmu, cb + kCbTlbsync, 0u);                 /* TLBSYNC */
    io_.Barrier();
    UINT32 st = io_.Read(Window::Smmu, cb + kCbTlbstatus);
    for (UINT32 i = 0; i < kTlbiSpinTries && (st & kCbTlbstatusSactive) != 0u; i++) {
        st = io_.Read(Window::Smmu, cb + kCbTlbstatus);
    }
    for (UINT32 i = 0; i < kTlbiSleepTries && (st & kCbTlbstatusSactive) != 0u; i++) {
        io_.DelayUs(10);
        st = io_.Read(Window::Smmu, cb + kCbTlbstatus);
    }
    if (status_out) *status_out = st;
}

VOID A650Smmu::TlbiAllBank(UINT32 bank, UINT32 *status_out)
{
    TRACE_SPAN_BEGIN(tTlbi);
    const UINT32 cb = SmmuCbOffset(bank);
    io_.Write(Window::Smmu, cb + kCbTlbiall, 1u);                 /* TLBIALL */
    io_.Barrier();
    UINT32 st = 0;
    TlbiSyncBank(bank, &st);
    if (status_out) *status_out = st;
    TRACE_SPAN_END(tTlbi, TAG_GPU, GPU_SMMU, kEvSmmuTlbi, (UINT64)bank);
}

/* 单 ASID 的 TLBI（ARM_SMMU_CB_S1_TLBIASID = CB(n)+0x610，写 ASID 值）。
 *
 * 为什么必须有它（GAP-22 Phase 2 的性能/正确性双红线）：
 *   - 每进程 VM 有自己的 ASID，硬件按 ASID 隔离 TLB。单进程的 BO 映射变化只需要
 *     作废它自己的走表结果；
 *   - 这里若用 TLBIALL，会把**所有** ASID 的结果一起作废：63 个其他进程在
 *     下一笔提交/取指时全部重走页表。真机上表现为"某个进程映射一块 BO，整机卡一下"。
 * 语义与 TlbiAllBank 完全一致（写 → barrier → TLBSYNC → 轮询 SACTIVE 落 0），
 * 所以两个函数的调用约束也相同：**无锁**，调用方已在 A650Smmu::lock_ 的临界区里。 */
VOID A650Smmu::TlbiAsidBank(UINT32 bank, UINT16 asid, UINT32 *status_out)
{
    TRACE_SPAN_BEGIN(tTlbi);
    __atomic_fetch_add(&tlbi_asid_, 1ull, __ATOMIC_RELAXED);   /* v116 遥测 */
    const UINT32 cb = SmmuCbOffset(bank);
    io_.Write(Window::Smmu, cb + kCbTlbiasid, (UINT32)asid);
    io_.Barrier();
    UINT32 st = 0;
    TlbiSyncBank(bank, &st);
    if (status_out) *status_out = st;
    TRACE_SPAN_END(tTlbi, TAG_GPU, GPU_SMMU, kEvSmmuTlbi, (UINT64)asid);
}

/* VA 级失效（ARM_SMMU_CB_S1_TLBIVAL = CB+0x620）。寄存器是 64 位语义：
 *   [51:0]  = VA[63:12]，[63:48] = ASID
 * 但 MMIO 只有 32 位口，所以每个 VA 拆成两次写：
 *   lo = (UINT32)(va >> 12)
 *   hi = ((UINT32)(va >> 44) & 0xfff) | ((UINT32)asid << 16)
 * 逐页写完之后**统一一次** TLBSYNC（每页一次 sync 会把 512 页变成 512 次等待）。
 * 与 Linux arm-smmu.c 的 arm_smmu_tlb_inv_range_s1(leaf=1) 同一个寄存器、同一套编码。
 * **无锁**，调用约束与 TlbiAllBank 相同。 */
VOID A650Smmu::TlbiVaRangeBank(UINT32 bank, UINT16 asid, UINT64 iova, BYTES bytes)
{
    TRACE_SPAN_BEGIN(tTlbi);
    __atomic_fetch_add(&tlbi_val_, 1ull, __ATOMIC_RELAXED);    /* v116 遥测 */
    const UINT32 cb = SmmuCbOffset(bank);
    UINT64 pages = ((UINT64)bytes + kSmmuPageMask) >> 12;
    if (pages == 0) pages = 1;
    UINT64 va = iova & ~((UINT64)kSmmuPageMask);
    for (UINT64 n = 0; n < pages; n++, va += 0x1000ull) {
        const UINT32 lo = (UINT32)(va >> 12);
        const UINT32 hi = ((UINT32)(va >> 44) & 0xfffu) | ((UINT32)asid << 16);
        io_.Write(Window::Smmu, cb + kCbTlbival, lo);
        io_.Write(Window::Smmu, cb + kCbTlbival + kCbReg64Hi, hi);
    }
    io_.Barrier();
    UINT32 st = 0;
    TlbiSyncBank(bank, &st);
    LOG_VERBOSE(TAG_GPU, GPU_SMMU, "tlbi va: bank=%u asid=%u iova=0x%llx pages=%llu status=0x%x\n",
                bank, (UINT32)asid, (unsigned long long)iova,
                (unsigned long long)pages, st);
    TRACE_SPAN_END(tTlbi, TAG_GPU, GPU_SMMU, kEvSmmuTlbi, (UINT64)asid);
}

/* ---- GAP-22 Phase 2：每进程 VM 的创建/激活/销毁 -------------------------- */

/* 建一个进程地址空间。前置条件（全部 fail-closed）：
 *   started_ && context_ready_ && split_cb_ —— 单 CB0 回退下"每进程独立页表"没有
 *   意义（所有流共用一个 CB，切 TTBR0 会把整个 GPU 的翻译一起换掉），直接拒绝。
 * 步骤：先让 kernel_vm_ 把共享内核子树（L1[1]）建好 → 拿锁找空槽 → 分配一个未被
 * 占用的 ASID → 建根表 → 绑共享子树 → flush。任一步失败都完整回滚。 */
Result A650Smmu::CreateVm(INT32 pid, const CHAR8 *comm, UINT32 *out_vm)
{
    TRACE_SPAN_BEGIN(tCreate);
    if (!out_vm) {
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::Argument;
    }
    *out_vm = kKernelVm;
    if (!started_) {
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::Argument;
    }
    if (!context_ready_ || !split_cb_) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "vm create refused: smmu not ready (started=%u ctx=%u split=%u)\n",
                  (UINT32)started_, (UINT32)context_ready_, (UINT32)split_cb_);
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::Unsupported;
    }

    /* 共享内核子树必须**先**存在：进程表只把 root_[1] 指过去，不复制任何一张表。 */
    /* v116：锁外预扩容 —— 本流程要 root(1) + 共享 L1[1] 的 L2(1) + 用户窗首个 L2(1)
     * 加余量，取 4。失败的锁内分配仍然会如实报 MemoryFailed（与旧行为一致）。 */
    (void)pt_pool_.EnsureCapacity(4u);
    UINT64 kern_l1_desc = 0;
    const Result ensured = kernel_vm_.EnsureL2(1u, &kern_l1_desc);
    if (ensured != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "vm create: kernel L1[1] subtree unavailable (%s)\n",
                  ResultName(ensured));
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return ensured;
    }

#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    /* 找空槽（线性 64 项）。 */
    UINT32 index = kMaxProcVms;
    for (UINT32 i = 0; i < kMaxProcVms; i++) {
        if (!proc_vms_[i].in_use) { index = i; break; }
    }
    if (index == kMaxProcVms) {
        unlock();
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "vm create refused: all %u process slots busy (pid=%d comm=%s)\n",
                  kMaxProcVms, pid, comm && comm[0] ? comm : "-");
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::MemoryFailed;
    }

    /* ASID 单调游标：范围 [kFirstProcVm .. max_asid]，跳过活跃槽位正在使用的值。
     * O(64) 扫描、零位图内存；单调前进保证"刚释放的 ASID 不会立刻被下一个进程
     * 复用"（那会让旧 TLB 条目在竞态窗口里命中新进程的页表）。 */
    const UINT32 max_asid = (asid_bits_ >= 16u) ? 65535u : 255u;
    const UINT32 asid_span = (max_asid >= kFirstProcVm) ? (max_asid - kFirstProcVm + 1u) : 0u;
    if (!asid_span) {
        unlock();
        LOG_ERROR(TAG_GPU, GPU_SMMU, "vm create refused: asid_bits=%u gives no usable ASID\n",
                  asid_bits_);
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::SmmuFailed;
    }
    UINT32 chosen_asid = 0;
    for (UINT32 tries = 0; tries < asid_span; tries++) {
        if (next_asid_ < kFirstProcVm || next_asid_ > max_asid) next_asid_ = kFirstProcVm;
        const UINT32 cand = next_asid_;
        next_asid_ = (cand >= max_asid) ? kFirstProcVm : (cand + 1u);
        bool used = false;
        for (UINT32 i = 0; i < kMaxProcVms; i++) {
            if (proc_vms_[i].in_use && (UINT32)proc_vms_[i].asid == cand) { used = true; break; }
        }
        if (!used) { chosen_asid = cand; break; }
    }
    if (!chosen_asid) {
        unlock();
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "vm create refused: no free ASID in [%u..%u] (live=%u)\n",
                  kFirstProcVm, max_asid, live_proc_vms_);
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return Result::MemoryFailed;
    }

    ProcVmSlot &slot = proc_vms_[index];
    ClearProcSlot(slot);                    /* 逐字段清（页表不可拷贝赋值） */
    slot.in_use = true;
    slot.vm_id = kFirstProcVm + index;
    slot.asid = (UINT16)chosen_asid;
    slot.pid = pid;
    if (comm) {
        UINT32 n = 0;
        while (n + 1u < (UINT32)sizeof(slot.comm) && comm[n]) { slot.comm[n] = comm[n]; ++n; }
        slot.comm[n] = '\0';
    }
    slot.vm.SetPool(&pt_pool_);
    slot.vm.SetIdentity(slot.vm_id, slot.asid, kSmmuCbGpu);
    /* v116：A/B 开关下发到新表。空 L3 回收**只**给进程 VM（内核固定表与共享的
     * L1[1] 子树永不回收）。 */
    slot.vm.SetLargePages(large_pages_);
    slot.vm.SetReclaimEmptyL3(l3_reclaim_);

    Result r = slot.vm.Init();
    if (r == Result::Ok) r = slot.vm.BindSharedL1(1u, kern_l1_desc);
    if (r == Result::Ok) r = slot.vm.Flush();
    if (r != Result::Ok) {
        /* 回滚：Free() 只归还本表自有的表（共享内核 L2 不在其中），然后清槽。 */
        ClearProcSlot(slot);
        unlock();
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "vm create failed: pid=%d comm=%s slot=%u (%s)\n",
                  pid, comm && comm[0] ? comm : "-", index, ResultName(r));
        TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, 0u);
        return r;
    }
    ++live_proc_vms_;
    const UINT32 live = live_proc_vms_;
    const UINT32 vm_id = slot.vm_id;
    const UINT32 asid = (UINT32)slot.asid;
    const UINT64 ttbr0 = slot.vm.Ttbr0();
    const UINT32 pt_used = pt_pool_.UsedTables();
    unlock();

    *out_vm = vm_id;
    LOG_INFO(TAG_GPU, GPU_SMMU,
             "vm create: id=%u asid=%u pid=%d comm=%s root=0x%llx (live=%u, pt_used=%u)\n",
             vm_id, asid, pid, comm && comm[0] ? comm : "-",
             (unsigned long long)(ttbr0 & 0x0000ffffffffffffull), live, pt_used);
    TRACE_SPAN_END(tCreate, TAG_GPU, GPU_SMMU, kEvSmmuCreate, (UINT64)vm_id);
    return Result::Ok;
}

/* 切 CB0.TTBR0 到该 VM。
 *
 * 调用约束（由 A650Cp::EnsureVmLocked 保证）：已持 dispatch_lock_，且**已经**把
 * 在途工作 drain 干净（retired fence >= issued）。这里只做「写 → 回读比对」：
 *   - **不做 TLBIALL**：每进程独立 ASID，硬件按 ASID 隔离 TLB。TLBIALL 会把内核
 *     子树的走表结果一起丢掉（内核子树被所有 ASID 共享），每切一次就是一次全局抖动；
 *   - 回读必须逐位一致（ASID[63:48] + PA[39:12]）：写不进去的 CB0 意味着下一笔提交
 *     会翻译到**上一个进程**的地址空间里（跨进程串显存），必须立刻 fail-closed。 */
Result A650Smmu::ActivateVm(UINT32 vm)
{
    TRACE_SPAN_BEGIN(tActivate);
    if (!context_ready_) return Result::Argument;
    /* kGmuVm 是 CB1 的地址空间，不能拿来做 CB0.TTBR0 的目标。这个判断不碰页表，
     * 放在锁外无害。 */
    if (vm != kKernelVm && vm < kFirstProcVm) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "activate refused: vm=%u is not a CB0 address space\n", vm);
        TRACE_SPAN_END(tActivate, TAG_GPU, GPU_SMMU, kEvSmmuActivate, (UINT64)vm);
        return Result::Argument;
    }

    /* H5（UAF 修复）：ResolveVm + Ttbr0() 必须在 lock_ **之内**读。
     * 旧顺序是"锁外 ResolveVm → 锁外读 Ttbr0 → 拿锁 → 写 MMIO"：进程槽位里的
     * A650Vm 是 proc_vms_[] 的成员，并发 DestroyVm 会在我们拿到锁之前就把它
     * Free() 掉（归还根表、清 in_use、live_proc_vms_--），于是写进 CB0.TTBR0 的
     * 是一个**已归还**的根表 PA —— 硬件随后就拿它走表，读到已被别人复用的页
     * （跨进程串显存 / pmap 断言 panic）。现在解析与读取都在同一临界区内，
     * DestroyVm 的 Free() 也在同一把锁里，二者不可能交错。 */
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    UINT64 ttbr0 = 0;
    UINT64 rb = 0;
    BOOL matched = false;
    BOOL found = true;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    const A650Vm *const target = ResolveVm(vm);
    if (!target) {
        found = false;
    } else {
        ttbr0 = target->Ttbr0();
        io_.Barrier();
        io_.Write(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)ttbr0);
        io_.Write(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(ttbr0 >> 32));
        io_.Barrier();
        rb = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
             (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
        matched = SameTtbr0(rb, ttbr0);
        if (matched) active_cb0_vm_ = vm;
    }
    unlock();

    if (!found) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "activate refused: vm=%u does not exist\n", vm);
        TRACE_SPAN_END(tActivate, TAG_GPU, GPU_SMMU, kEvSmmuActivate, (UINT64)vm);
        return Result::Argument;
    }
    if (!matched) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "activate vm=%u: CB0.TTBR0 readback mismatch (rb=0x%llx want=0x%llx)\n",
                  vm, (unsigned long long)rb, (unsigned long long)ttbr0);
        TRACE_SPAN_END(tActivate, TAG_GPU, GPU_SMMU, kEvSmmuActivate, 0u);
        return Result::SmmuFailed;
    }
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "activate vm=%u: cb0 ttbr0=0x%llx (no tlbi, per-asid)\n",
              vm, (unsigned long long)ttbr0);
    TRACE_SPAN_END(tActivate, TAG_GPU, GPU_SMMU, kEvSmmuActivate, (UINT64)vm);
    return Result::Ok;
}

/* 销毁一个进程地址空间。顺序是硬红线（GAP-22 Phase 2）：
 *   ① 若 CB0 正指着它，先切回 kernel_vm_（否则释放根表后硬件还在用它走表）；
 *   ② **先** TLBIASID —— 此时页表页与 ASID 都还有效，hardware 仍可能缓存着该
 *      ASID 的走表结果；先释放页表再 TLBI 就等于让硬件读已归还（可能已被复用）
 *      的物理页；
 *   ③ 逐张表还给 pt_pool_（共享内核 L2 不在本表 l2_[]，绝不会被误释放）；
 *   ④ 清槽 + live_proc_vms_-- （ASID 从这一刻起可被游标重新命中）。 */
VOID A650Smmu::DestroyVm(UINT32 vm)
{
    if (vm < kFirstProcVm) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "vm destroy ignored: vm=%u is not a process vm\n", vm);
        return;
    }
    /* ① 兜底切离（调用方的 QuiesceAndDetachVm 本应已经切过；这里防漏）。 */
    if (__atomic_load_n(&active_cb0_vm_, __ATOMIC_ACQUIRE) == vm) {
        LOG_WARN(TAG_GPU, GPU_SMMU,
                 "vm destroy: vm=%u was still active on CB0, detaching to kernel first\n", vm);
        (void)ActivateVm(kKernelVm);
    }

#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    ProcVmSlot *const slot = FindProcSlot(vm);
    if (!slot) {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
        LOG_ERROR(TAG_GPU, GPU_SMMU, "vm destroy ignored: vm=%u not found\n", vm);
        return;
    }
    const UINT16 asid = slot->asid;
    const INT32 pid = slot->pid;   /* ProcVmSlot::pid 是 INT32：日志用 %d，不做有符号/无符号转换 */
    CHAR8 comm[sizeof(slot->comm)]{};
    for (UINT32 i = 0; i < (UINT32)sizeof(comm); i++) comm[i] = slot->comm[i];

    /* ② 先作废该 ASID 的走表结果（页表页与 ASID 都还在）。 */
    UINT32 st = 0;
    TlbiAsidBank(kSmmuCbGpu, asid, &st);

    /* ③ 逐张归还本表自有的 L3/L2/root。 */
    slot->vm.Free();
    slot->vm_id = 0;
    slot->asid = 0;
    slot->pid = 0;
    slot->in_use = false;
    if (live_proc_vms_) --live_proc_vms_;
    const UINT32 live = live_proc_vms_;
    const UINT32 pt_used = pt_pool_.UsedTables();
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif

    LOG_INFO(TAG_GPU, GPU_SMMU,
             "vm destroy: id=%u asid=%u pid=%d comm=%s (live=%u, pt_used=%u, tlbi_status=0x%x)\n",
             vm, (UINT32)asid, pid, comm[0] ? comm : "-", live, pt_used, st);
}

/* 故障现场对质（GAP-22 Phase 2）：A650Cp::RingTimeoutDiag 在发现超时后第一时间调它。
 * 目的很具体：弱/错/丢 TTBR0 切换与 ASID 隔离的真机故障，症状全是同一个
 * "CP 停在某个地址上不动"，唯一能区分的证据是"CB0.TTBR0 现在到底指向谁"。
 * 一次打印：GFSR、CB0/CB1 的 FSR/FAR/FSYNR0、CB0.TTBR0 实时回读、当前活跃 VM 的
 * id/asid/pid/comm/期望 TTBR0/是否一致，以及故障地址的 PTE。 */
VOID A650Smmu::DumpActiveFault(UINT64 fault_va)
{
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    const UINT32 gfsr = io_.Read(Window::Smmu, kSmmuGfsr);
    const UINT32 cb0_fsr = io_.Read(Window::Smmu, cb0 + kCbFsr);
    const UINT64 cb0_far = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbFarHi) << 32) |
                           (UINT64)io_.Read(Window::Smmu, cb0 + kCbFarLo);
    const UINT32 cb0_fsynr0 = io_.Read(Window::Smmu, cb0 + kCbFsynr0);
    const UINT32 cb1_fsr = io_.Read(Window::Smmu, cb1 + kCbFsr);
    const UINT64 cb1_far = ((UINT64)io_.Read(Window::Smmu, cb1 + kCbFarHi) << 32) |
                           (UINT64)io_.Read(Window::Smmu, cb1 + kCbFarLo);
    const UINT32 cb1_fsynr0 = io_.Read(Window::Smmu, cb1 + kCbFsynr0);
    const UINT64 ttbr0_rb = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                            (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);

    const UINT32 active = __atomic_load_n(&active_cb0_vm_, __ATOMIC_ACQUIRE);
    A650Vm *const target = ResolveVm(active);
    const UINT64 want = target ? target->Ttbr0() : 0ull;
    const UINT32 asid = target ? (UINT32)target->Asid() : 0u;
    INT32 pid = 0;
    CHAR8 comm[20]{};
    if (active >= kFirstProcVm) {
        const ProcVmSlot *const slot = FindProcSlot(active);
        if (slot) {
            pid = slot->pid;
            for (UINT32 i = 0; i < (UINT32)sizeof(comm); i++) comm[i] = slot->comm[i];
        }
    }

    LOG_ERROR(TAG_GPU, GPU_SMMU,
              "fault vm=%u asid=%u pid=%d comm=%s fault_va=0x%llx\n",
              active, asid, pid, comm[0] ? comm : "-", (unsigned long long)fault_va);
    LOG_ERROR(TAG_GPU, GPU_SMMU,
              "fault gfsr=0x%x cb0_fsr=0x%x(TF=%u AFF=%u PF=%u EF=%u MULTI=%u) "
              "far=0x%llx fsynr0=0x%x(IND=%u PNU=%u WNR=%u)\n",
              gfsr, cb0_fsr,
              (UINT32)((cb0_fsr >> 1) & 1u), (UINT32)((cb0_fsr >> 2) & 1u),
              (UINT32)((cb0_fsr >> 3) & 1u), (UINT32)((cb0_fsr >> 4) & 1u),
              (UINT32)((cb0_fsr >> 31) & 1u),
              (unsigned long long)cb0_far, cb0_fsynr0,
              (UINT32)((cb0_fsynr0 >> 6) & 1u), (UINT32)((cb0_fsynr0 >> 5) & 1u),
              (UINT32)((cb0_fsynr0 >> 4) & 1u));
    LOG_ERROR(TAG_GPU, GPU_SMMU,
              "fault cb1_fsr=0x%x far=0x%llx fsynr0=0x%x\n",
              cb1_fsr, (unsigned long long)cb1_far, cb1_fsynr0);
    LOG_ERROR(TAG_GPU, GPU_SMMU,
              "fault cb0_ttbr0_readback=0x%llx expected=0x%llx match=%u\n",
              (unsigned long long)ttbr0_rb, (unsigned long long)want,
              SameTtbr0(ttbr0_rb, want) ? 1u : 0u);
    UINT64 leaf = 0;
    if (DescribeVm(active, fault_va, &leaf) == Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "fault pte(0x%llx)=0x%llx valid=%u af=%u ap=%u attr=%u sh=%u\n",
                  (unsigned long long)fault_va, (unsigned long long)leaf,
                  (UINT32)(leaf & 3ull), (UINT32)((leaf >> 10) & 1u),
                  (UINT32)((leaf >> 6) & 3u), (UINT32)((leaf >> 2) & 7u),
                  (UINT32)((leaf >> 8) & 3u));
    } else {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "fault pte(0x%llx): unsupported vm=%u\n",
                  (unsigned long long)fault_va, active);
    }
}

/* 编一个 context bank 的完整 stage-1 映像。
 *
 * 这台 SMMU 没有 stage-2：ID0.S2TS(bit29)=0、ID1.NUMS2CB[23:16]=0，所有 bank 都是
 * S1-only。之前按 stage-2 写（CBAR.Type=0 + VTCR + stage-2 叶子）会被硬件当
 * stage-1 解释：叶子 AP=0b11 在 stage-1 是**只读**，GMU 往 0x60000000 的写立刻
 * permission fault，CFCFG=0 时 abort 而不是复位保留，CM3 的 AHB 访问拿不到应答。
 * 字段与 ArmSmmu4K kit / 同型机工作实现逐位一致：
 *   CBAR = 0x1F300  Type=1 (S1_TRANS_S2_BYPASS), BPSHCFG=NSH, S1_MEMATTR=0xF
 *   CBA2R= 1        AArch64
 *   TCR2 = 0x38011  (ASID 16-bit, PS=1 → 36 位输出)
 *   TCR  = 0x80802020 (TG0=4K, T0SZ=32, SH0=outer, IRGN0=ORGN0=NC, EPD1=1)
 *   MAIR0= 0xFF44   (attr0 = 0x44 = Normal Non-Cacheable；叶子 AttrIndx=0)
 *   TTBR0= ASID<<48 | RootPa
 *   SCTLR= 0x1167   (M|TRE|AFE|CFIE|CFRE|HUPCF|ASIDPNE, CFCFG=0 no-stall)
 * 写入顺序：CBAR/CBA2R → TCR2 → TCR → TTBR0 → TTBR1 → MAIR0 →（Flush）→ MAIR1 →
 *          清 FSR → SCTLR → 清 ACTLR.CPRE → CB 局部 TLBIALL。 */
Result A650Smmu::ProgramBank(UINT32 bank, A650Vm &vm)
{
    const UINT32 cb = SmmuCbOffset(bank);
    io_.Write(Window::Smmu, SmmuCbarOffset(bank), kCbarStage1Bypass);
    io_.Write(Window::Smmu, SmmuCba2rOffset(bank), kCba2rVa64);
    io_.Write(Window::Smmu, cb + kCbTcr2, kTcr2Asid16Ps36);
    io_.Write(Window::Smmu, cb + kCbTcr, kTcrStage1Va32);

    const UINT64 ttbr0 = vm.Ttbr0();
    io_.Write(Window::Smmu, cb + kCbTtbr0Lo, (UINT32)ttbr0);
    io_.Write(Window::Smmu, cb + kCbTtbr0Hi, (UINT32)(ttbr0 >> 32));
    const UINT64 asid = vm.Asid();
    io_.Write(Window::Smmu, cb + kCbTtbr1Lo, (UINT32)(asid << 16)); /* TTBR1 low: ASID 在 [63:48] */
    io_.Write(Window::Smmu, cb + kCbTtbr1Hi, (UINT32)(asid >> 16)); /* TTBR1 high: ASID[63:48] */
    /* MAIR0 = 0x0000ff44（**小端字节序**）：字节 0 = 0x44 → Attr0 = Normal NC，
     * 字节 1 = 0xFF → Attr1 = Normal WB-RW-Alloc。叶子 AttrIndx=0 取 NC、
     * AttrIndx=1 取 WB-RWA（见 A650SmmuPageTable::LeafUnprivFor / GAP-10）。
     * 不要把它当 0x00ff4400 去理解：那是把字节 0/1 读反了。 */
    io_.Write(Window::Smmu, cb + kCbMair0, kMair0NcWb);
    /* 启用前把页表清到 PoC：walk 是 Non-Cacheable，表却是可缓存写给内存的。 */
    const Result flushed = vm.Flush();
    if (flushed != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "cb%u page table flush failed: %s\n", bank, ResultName(flushed));
        return flushed;
    }
    io_.Write(Window::Smmu, cb + kCbMair1, 0u);
    io_.Barrier();

    /* CBn_FSR 是 W1C 粘滞位（TF=bit1/AFF=bit2/PF=bit3/EF=bit4/...），
     * 不清会一直看到旧故障。 */
    io_.Write(Window::Smmu, cb + kCbFsr, 0xffffffffu);
    io_.Barrier();

    /* ---- GAP-10：清 ACTLR.CPRE（MMU-500 errata 841119 / 826419）----
     * 顺序与同型机（SM8250 / TB-J716F）硬件实测通过的实现逐条对齐：
     *   程序完整个 CB 映像，启用 SCTLR，然后 read ACTLR(+0x04) → write(ACTLR & ~2)
     *   → barrier → readback → TLBIALL + TLBSYNC。
     * CPRE 必须在 SCTLR.M=1 之后清，再用 TLBI 把已经走赢的旧翻译全部作废
     * （CPRE 不在 TLBI 范围内生效，不配 TLBI 就只是写了个寄存器位）。 */
    io_.Write(Window::Smmu, cb + kCbSctlr, kSctlrStage1Enable);
    io_.Barrier();
    {
        const UINT32 actlr = io_.Read(Window::Smmu, cb + kCbActlr);
        /* v116：默认路径与 v115 逐位一致（只清 CPRE）；`dagu-gpu-actlr=1` 时改写
         * vendor 的 qcom,actlr=0x32B 做单变量 A/B。 */
        const UINT32 want = actlr_override_ ? kActlrQcom : (actlr & ~kCbActlrCpre);
        io_.Write(Window::Smmu, cb + kCbActlr, want);
        io_.Barrier();
        const UINT32 after = io_.Read(Window::Smmu, cb + kCbActlr);
        LOG_DEBUG(TAG_GPU, GPU_SMMU,
                  "cb%u ACTLR 0x%x -> 0x%x (want=0x%x, ab=%u%s)\n",
                  bank, actlr, after, want, actlr_override_,
                  actlr_override_ ? " qcom,actlr" : " CPRE bit1 cleared");
        /* 只看默认路径：actlr=1 时 0x32B 本来就带 CPRE，报"仍然置位"是噪音。 */
        if (!actlr_override_ && (after & kCbActlrCpre)) {
            /* 不致命（同型机上也有写不进去的情形），但必须可见：WB 叶子一致性
             * 再出问题时，这里就是第一个要看的现场。 */
            LOG_ERROR(TAG_GPU, GPU_SMMU, "cb%u ACTLR.CPRE still set after write: 0x%x\n",
                      bank, after);
        }
    }
    UINT32 st = 0;
    TlbiAllBank(bank, &st);
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "cb%u ttbr0=0x%llx tlbi sync status=0x%x\n",
              bank, (unsigned long long)ttbr0, st);
    return Result::Ok;
}

Result A650Smmu::InitContext()
{
    if (!started_) return Result::Argument;

    const UINT32 id2 = io_.Read(Window::Smmu, kSmmuId2);
    const UINT32 vtcr = VtcrFromId2(id2);
    if (!vtcr) return Result::Argument;
    const UINT32 id0 = io_.Read(Window::Smmu, kSmmuId0);

    /* 两个地址空间的根表都要在编程前就绪；GMU 侧失败就回退单 CB0（fail-closed）。 */
    Result r = kernel_vm_.Init();
    if (r != Result::Ok) return r;
    if (!kernel_vm_.RootPa()) return Result::Argument;
    if (split_cb_) {
        r = gmu_vm_.Init();
        if (r != Result::Ok || !gmu_vm_.RootPa()) {
            LOG_ERROR(TAG_GPU, GPU_SMMU, "gmu vm root allocation failed (%s): single CB0\n",
                      ResultName(r));
            split_cb_ = false;
        }
    }

    /* SMR/S2CR 一律按 **索引 = StreamID** 写，与 vendor 二进制逐条对齐：
     *   arm-smmu-regs.h: GR0_SMR(n)=0x800+4n、GR0_S2CR(n)=0xC00+4n
     *   vendor DT: gfx3d_user iommus <&kgsl_smmu 0x0 0x401>（SID 0, mask 0x401）
     *              gmu_user    iommus <&kgsl_smmu 0x4 0x400>（SID 4, mask 0x400）
     *              gmu_kernel  iommus <&kgsl_smmu 0x5 0x400>（SID 5, mask 0x400）
     *   arm-smmu.c:2861 arm_smmu_write_smr: SMR = id | mask<<16，非 EXIDS 时置 VALID(bit31)
     *   arm-smmu.c:2871 arm_smmu_write_s2cr: type<<16 | cbndx | SHCFG_NSH<<8 */
    const BOOL exids = (id0 & kSmmuId0Exids) != 0;
    /* arm-smmu.c:5411 size = (id0 >> ID0_NUMSMRG_SHIFT) & ID0_NUMSMRG_MASK；
     * 实测 ID0=0x4c017e06 → 6，与 dmesg "6 register groups" 一致，是**个数**不是 n-1。 */
    const UINT32 num_smr = id0 & kSmmuId0NumsmrgMask;
    if (!num_smr) return Result::Argument;   /* 与 arm-smmu.c:5414 一致：无 SMR 直接失败 */
    const UINT32 exid_valid = exids ? (1u << 10) : 0u;

    /* 先清成"不匹配"：SMR=0（VALID 未置位），S2CR=FAULT(=2)。
     * 注意不能写 TYPE=BYPASS：同 SoC 家族固件上 BYPASS 的 S2CR 读回是 FAULT。 */
    const UINT32 fault = (2u << 16) | (0u << 8);
    for (UINT32 i = 0; i < num_smr; i++) {
        io_.Write(Window::Smmu, kSmmuSmrBase + i * 4, 0u);
        io_.Write(Window::Smmu, kSmmuS2crBase + i * 4, fault);
    }

    /* P0：4 条**带 mask** 的路由（vendor DT kona-gpu.dtsi 的 <&kgsl_smmu id mask>）：
     *   {0, 0x401} → CB0：覆盖 0/1/0x400/0x401（gfx3d_user/gfx3d_secure + TBU1 变体）
     *   {2, 0x400} → CB0：覆盖 2/0x402（旧 6 条精确匹配里**漏掉**的一条）
     *   {4, 0x400} → CB1：覆盖 4/0x404（旧写法漏掉；未拆分时回退 CB0）
     *   {5, 0x400} → CB1：覆盖 5/0x405（gmu_kernel + TBU1 变体；未拆分时回退 CB0）
     * MASK 语义（arm-smmu.c:2861 arm_smmu_write_smr）：SMR = id | mask<<16，硬件按
     * "(streamid ^ id) & ~(mask | EXIDVALID_MASK) == 0" 匹配，所以 0x400 位被忽略，
     * 一条条目同时覆盖 TBU0 与 TBU1。只有 5 位 MASK（0x1f）装不下 0x400 ——
     * 这颗 SMMU 的安全态 SMR 用 16 位 ID + 16 位 MASK，与 arm-smmu-regs.h 一致。
     * 剩下的槽位（SMR[4..5]）保持上面清成的 SMR=0 / S2CR=FAULT：未匹配的流一律
     * FAULT（本 SoC 家族固件上 BYPASS 读回也是 FAULT，写 BYPASS 没有意义）。 */
    for (UINT32 i = 0; i < kRouteCount; i++) {
        if (i >= num_smr) break;
        const SmrRoute &route = kRoutes[i];
        UINT32 smr = (route.id & 0x7fffu) | ((route.mask & 0x7fffu) << 16);
        if (!exids) smr |= (1u << 31);            /* SMR_VALID */
        const UINT32 cbndx = (split_cb_ && route.split_bank) ? kSmmuCbGmu : kSmmuCbGpu;
        /* type=TRANS(0) | cbndx | SHCFG=NSH（=0） | EXIDVALID。v116 把 SHCFG 显式写成
         * 具名常量（值本来相同），让 `dagu-gpu-actlr=1` 的 A/B 有据可查。 */
        const UINT32 s2cr = (0u << 16) | cbndx | kS2crShcfgNsh | exid_valid;
        io_.Write(Window::Smmu, kSmmuSmrBase + i * 4, smr);
        io_.Write(Window::Smmu, kSmmuS2crBase + i * 4, s2cr);
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "smr[%u]=0x%x (id=0x%x mask=0x%x) -> cb%u\n",
                  i, smr, route.id, route.mask, cbndx);
    }
    LOG_DEBUG(TAG_GPU, GPU_SMMU,
              "routes: cb0={0/1/400/401, 2/402} cb1={4/404, 5/405} (%u of %u slots used, "
              "rest FAULT, split=%u)\n", kRouteCount, num_smr, (UINT32)split_cb_);

    if (split_cb_) {
        r = ProgramBank(kSmmuCbGpu, kernel_vm_);
        if (r != Result::Ok) return r;
        r = ProgramBank(kSmmuCbGmu, gmu_vm_);
        if (r != Result::Ok) return r;
        context_ready_ = true;
        LOG_INFO(TAG_GPU, GPU_SMMU,
                 "smmu cb split: cb0={0/1/400/401, 2/402}->0 ttbr0=0x%llx, "
                 "cb1={4/404, 5/405}->1 ttbr0=0x%llx (asid=%u-bit)\n",
                 (unsigned long long)kernel_vm_.Ttbr0(),
                 (unsigned long long)gmu_vm_.Ttbr0(), asid_bits_);
    } else {
        r = ProgramBank(kSmmuCbGpu, kernel_vm_);
        if (r != Result::Ok) return r;
        context_ready_ = true;
        LOG_INFO(TAG_GPU, GPU_SMMU, "SMMU CB0 context ready: %u stream routes live, TTBR0=0x%llx\n",
                 kRouteCount, (unsigned long long)kernel_vm_.RootPa());
    }

    LOG_DEBUG(TAG_GPU, GPU_SMMU, "ctx: cb0 cbar=0x%x tcr=0x%x ttbr0=0x%llx sctlr=0x%x\n",
              io_.Read(Window::Smmu, SmmuCbarOffset(kSmmuCbGpu)),
              io_.Read(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbTcr),
              (unsigned long long)kernel_vm_.Ttbr0(),
              io_.Read(Window::Smmu, SmmuCbOffset(kSmmuCbGpu) + kCbSctlr));
    return Result::Ok;
}

/* 真机非破坏性验收：CB0.TTBR0 的 ASID **2→3→2** 往返切换。
 *
 * 证明两件事：
 *   1) CB0.TTBR0 在 SCTLR.M=1 之后**依然可写**（不是被硬件锁死的只读影子）；
 *   2) 改 CB0 的 ASID 不会连带把 CB1（ASID=1）打坏（这颗 SMMU 的两个 bank 真独立）。
 * 全程只动 TTBR0 的 ASID 位，根表不变，所以 CP 侧地址翻译结果不变；切回 ASID=2
 * 之后现场与进入前逐位相同。
 *
 * Phase 2 起 kernel_vm_ 的 ASID 是 2（不是 1）：探针必须用一个**既不是 1 也不是 2**
 * 的临时值，否则“切过去再切回来”根本不是一次切换（旧代码 1→2→1 在 kernel=2 之后
 * 就退化成 2→2→2，什么都验证不到）。 */
Result A650Smmu::VerifyCb0Ttbr0Switch()
{
    if (!split_cb_ || !context_ready_) return Result::Unsupported;
    const UINT64 root_pa = kernel_vm_.RootPa();
    if (!root_pa) return Result::SmmuFailed;
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);
    const UINT64 asid_home = kernel_vm_.Asid();          /* 2 */
    const UINT64 asid_probe = asid_home + 1ull;          /* 3：既不是 CB0 的 2 也不是 CB1 的 1 */

    const UINT64 asid2 = (asid_probe << 48) | root_pa;
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid2);
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid2 >> 32));
    io_.Barrier();
    const UINT64 rb2 = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                       (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
    const UINT32 cb1_fsr = io_.Read(Window::Smmu, cb1 + kCbFsr);
    if (((rb2 >> 48) & 0xffffull) != asid_probe || !SameTtbr0(rb2, asid2) ||
        (cb1_fsr & 0xffu) != 0u) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "smmu split live-verify: cb0 asid->%llu failed (rb=0x%llx want=0x%llx cb1_fsr=0x%x)\n",
                  (unsigned long long)asid_probe,
                  (unsigned long long)rb2, (unsigned long long)asid2, cb1_fsr);
        return Result::SmmuFailed;
    }

    /* 切回 ASID=2：顺便测一次往返切换，并把硬件状态恢复成进入前的样子。 */
    const UINT64 asid1 = kernel_vm_.Ttbr0();
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid1);
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid1 >> 32));
    io_.Barrier();
    const UINT64 rb1 = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                       (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
    const UINT32 cb1_fsr2 = io_.Read(Window::Smmu, cb1 + kCbFsr);
    if (!SameTtbr0(rb1, asid1) || (cb1_fsr2 & 0xffu) != 0u) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "smmu split live-verify: cb0 asid->%llu failed (rb=0x%llx want=0x%llx cb1_fsr=0x%x)\n",
                  (unsigned long long)asid_home,
                  (unsigned long long)rb1, (unsigned long long)asid1, cb1_fsr2);
        return Result::SmmuFailed;
    }
    LOG_INFO(TAG_GPU, GPU_SMMU,
             "smmu split live-verify: cb0 ttbr0 switch asid %llu->%llu->%llu ok (rb=0x%llx), cb1_fsr=0x%x\n",
             (unsigned long long)asid_home, (unsigned long long)asid_probe,
             (unsigned long long)asid_home, (unsigned long long)rb1, cb1_fsr2);
    return Result::Ok;
}

} // namespace dagu_gpu
