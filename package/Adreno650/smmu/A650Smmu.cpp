/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Smmu.h"
#include "A650SmmuRegs.h"
#include "DebugUtil/DebugUtil.h"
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

/* 6 条流路由，顺序与 v111 完全一致（GPU 4 条 + GMU 2 条）。 */
constexpr UINT32 kRoutes[] = {0, 0x400, 1, 0x401, 5, 0x405};
constexpr UINT32 kRouteCount = sizeof(kRoutes) / sizeof(kRoutes[0]);
constexpr UINT32 kGpuRouteCount = 4u;   /* 前 4 条是 GPU/CP 侧 → CB0 */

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
    /* GAP-22 Phase 1：两个地址空间共用一块按需页表池，但各有独立根表。 */
    kernel_vm_.SetPool(&pt_pool_);
    kernel_vm_.SetIdentity(0u, 1u, kSmmuCbGpu);
    gmu_vm_.SetPool(&pt_pool_);
    gmu_vm_.SetIdentity(1u, 1u, kSmmuCbGmu);
    ParseSplitBootArg();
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
    /* 两个 VM 的表都还给 pt_pool_，最后销毁池。页表 Free() 幂等，成员析构里的
     * 第二遍调用是空操作。 */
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

A650Vm *A650Smmu::ResolveVm(UINT32 vm)
{
    /* fail-closed：未拆分时 GMU 侧流也落在 CB0（kernel_vm_），绝不指向 CB1。 */
    if (split_cb_ && vm == kGmuVm) return &gmu_vm_;
    return &kernel_vm_;
}

const A650Vm *A650Smmu::ResolveVm(UINT32 vm) const
{
    if (split_cb_ && vm == kGmuVm) return &gmu_vm_;
    return &kernel_vm_;
}

UINT64 A650Smmu::VmTtbr0ForTest(UINT32 vm) const
{
    return ResolveVm(vm)->Ttbr0();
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
    if (!started_) return Result::Argument;
    A650Vm *const target = ResolveVm(vm);
    /* 页表（含按需 chunk）在进入临界区之前备好：锁内只有内存写 + MMIO。 */
    Result r = target->Init();
    if (r != Result::Ok) return r;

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

    r = target->Map(iova, pa, bytes, leaf_bits);
    if (r != Result::Ok) { unlock(); return r; }

    /* 映射要在 SCTLR 使能之后也安全：SMMU 的 walk 是 Non-Cacheable，而新建的
     * L2/L3 与叶子是 CPU 用可缓存 VA 写的。若不做 clean + TLBI，walk 可能读到
     * 0 或旧值（CP 的三块就是在 InitContext 之后才映射的）。
     * 启用前的映射也走这里，等于多做一次，可接受。 */
    if (context_ready_) {
        const Result flushed = target->Flush();
        if (flushed != Result::Ok) { unlock(); return flushed; }
        /* ARM_SMMU_CB_S1_TLBIALL = CB+0x618 —— 之前写成 cb+0x18 是个空地址，
         * TLBI 从未执行过，导致映射变更后硬件一直用缓存的旧走表结果。 */
        TlbiAllBank(target->Bank());
    }
    UINT64 dl1 = 0, dl2 = 0, dl3 = 0;
    const UINT64 root_pa = target->RootPa();
    const UINT64 *root = target->Root();
    const UINT64 root0 = root ? root[0] : 0;
    (void)target->Describe(iova, &dl1, &dl2, &dl3);
    unlock();
    LOG_VERBOSE(TAG_GPU, GPU_SMMU,
                "map vm=%u bank=%u iova=0x%llx leaf=0x%llx root_pa=0x%llx root[0]=0x%llx "
                "l1=0x%llx l2=0x%llx l3=0x%llx\n",
                vm, target->Bank(), (unsigned long long)iova, (unsigned long long)leaf_bits,
                (unsigned long long)root_pa,
                (unsigned long long)root0, (unsigned long long)dl1,
                (unsigned long long)dl2, (unsigned long long)dl3);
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
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };
    if (target->Unmap(iova, bytes) != Result::Ok) { unlock(); return; }
    if (context_ready_) {
        /* 与 MapWithBits 相同的两条要求：页表要 clean 到 PoC，硬件缓存要走表结果作废。 */
        if (target->Flush() == Result::Ok) TlbiAllBank(target->Bank());
    }
    unlock();
    LOG_VERBOSE(TAG_GPU, GPU_SMMU, "unmap vm=%u bank=%u iova=0x%llx bytes=0x%llx\n",
                vm, target->Bank(), (unsigned long long)iova, (unsigned long long)bytes);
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
    const A650Vm *const target = ResolveVm(vm);
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    const Result r = target->Describe(iova, &l1, &l2, &l3);
    *leaf = l3;
    /* 把三级链路一起打出来：哪一级是 0，就是哪一级没写/没挂接。 */
    LOG_DEBUG(TAG_GPU, GPU_SMMU,
              "describe vm=%u bank=%u 0x%llx: root_pa=0x%llx l1=0x%llx l2=0x%llx l3=0x%llx\n",
              vm, target->Bank(), (unsigned long long)iova, (unsigned long long)target->RootPa(),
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
VOID A650Smmu::TlbiAllBank(UINT32 bank, UINT32 *status_out)
{
    const UINT32 cb = SmmuCbOffset(bank);
    io_.Write(Window::Smmu, cb + kCbTlbiall, 1u);                 /* TLBIALL */
    io_.Barrier();
    io_.Write(Window::Smmu, cb + kCbTlbsync, 0u);                 /* TLBSYNC */
    io_.Barrier();
    /* TLBSTATUS.SACTIVE(bit0) 必须落 0，否则同步没完成。 */
    UINT32 st = 0;
    for (UINT32 i = 0; i < 100; i++) {
        st = io_.Read(Window::Smmu, cb + kCbTlbstatus);
        if ((st & kCbTlbstatusSactive) == 0u) break;
        io_.DelayUs(10);
    }
    if (status_out) *status_out = st;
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
        io_.Write(Window::Smmu, cb + kCbActlr, actlr & ~kCbActlrCpre);
        io_.Barrier();
        const UINT32 after = io_.Read(Window::Smmu, cb + kCbActlr);
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "cb%u ACTLR 0x%x -> 0x%x (CPRE bit1 cleared)\n",
                  bank, actlr, after);
        if (after & kCbActlrCpre) {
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

    /* 6 条路由填满 6 个 SMR 槽（ID0 & 0xff = 6）：
     *   GPU 侧 gfx3d_user/gfx3d_secure：SID 0、1 以及它们的 TBU1 变体 0x400、0x401
     *   GMU 侧 gmu_kernel：SID 5 及其 TBU1 变体 0x405
     * 关键：CP 的 SQE 取指走 GPU 侧 SID，漏登记时 CP 一启动就没有 SMR 匹配 →
     * abort、总线挂住。
     * GAP-22 Phase 1：拆开时前 4 条 → CB0（kernel_vm_）、后 2 条 → CB1（gmu_vm_）；
     * 未拆分时 6 条全部 → CB0，与 v111 逐条等价。 */
    for (UINT32 i = 0; i < kRouteCount; i++) {
        if (i >= num_smr) break;
        UINT32 smr = kRoutes[i];                  /* mask = 0：精确匹配 */
        if (!exids) smr |= (1u << 31);            /* SMR_VALID */
        const UINT32 cbndx = (split_cb_ && i >= kGpuRouteCount) ? kSmmuCbGmu : kSmmuCbGpu;
        const UINT32 s2cr = (0u << 16) | cbndx | (0u << 8) | exid_valid;   /* type=TRANS */
        io_.Write(Window::Smmu, kSmmuSmrBase + i * 4, smr);
        io_.Write(Window::Smmu, kSmmuS2crBase + i * 4, s2cr);
    }
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "routes: GPU 0/400/1/401 + GMU 5/405 (%u of %u slots, split=%u)\n",
              kRouteCount, num_smr, (UINT32)split_cb_);

    if (split_cb_) {
        r = ProgramBank(kSmmuCbGpu, kernel_vm_);
        if (r != Result::Ok) return r;
        r = ProgramBank(kSmmuCbGmu, gmu_vm_);
        if (r != Result::Ok) return r;
        context_ready_ = true;
        LOG_INFO(TAG_GPU, GPU_SMMU,
                 "smmu cb split: cb0=[0,400,1,401]->0 ttbr0=0x%llx, cb1=[5,405]->1 ttbr0=0x%llx (asid=%u-bit)\n",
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

/* 真机非破坏性验收：CB0.TTBR0 的 ASID 1→2→1 往返切换。
 *
 * 证明两件事：
 *   1) CB0.TTBR0 在 SCTLR.M=1 之后**依然可写**（不是被硬件锁死的只读影子）；
 *   2) 改 CB0 的 ASID 不会连带把 CB1 打坏（这颗 SMMU 的两个 bank 真独立）。
 * 全程只动 TTBR0 的 ASID 位，根表不变，所以 CP 侧地址翻译结果不变；切回 ASID=1
 * 之后现场与进入前逐位相同。 */
Result A650Smmu::VerifyCb0Ttbr0Switch()
{
    if (!split_cb_ || !context_ready_) return Result::Unsupported;
    const UINT64 root_pa = kernel_vm_.RootPa();
    if (!root_pa) return Result::SmmuFailed;
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cb1 = SmmuCbOffset(kSmmuCbGmu);

    const UINT64 asid2 = (2ull << 48) | root_pa;
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid2);
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid2 >> 32));
    io_.Barrier();
    const UINT64 rb2 = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                       (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
    const UINT32 cb1_fsr = io_.Read(Window::Smmu, cb1 + kCbFsr);
    if (((rb2 >> 48) & 0xffffull) != 2ull || !SameTtbr0(rb2, asid2) ||
        (cb1_fsr & 0xffu) != 0u) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "smmu split live-verify: cb0 asid->2 failed (rb=0x%llx want=0x%llx cb1_fsr=0x%x)\n",
                  (unsigned long long)rb2, (unsigned long long)asid2, cb1_fsr);
        return Result::SmmuFailed;
    }

    /* 切回 ASID=1：顺便测一次往返切换，并把硬件状态恢复成进入前的样子。 */
    const UINT64 asid1 = kernel_vm_.Ttbr0();
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)asid1);
    io_.Write(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(asid1 >> 32));
    io_.Barrier();
    const UINT64 rb1 = ((UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Hi) << 32) |
                       (UINT64)io_.Read(Window::Smmu, cb0 + kCbTtbr0Lo);
    const UINT32 cb1_fsr2 = io_.Read(Window::Smmu, cb1 + kCbFsr);
    if (!SameTtbr0(rb1, asid1) || (cb1_fsr2 & 0xffu) != 0u) {
        LOG_ERROR(TAG_GPU, GPU_SMMU,
                  "smmu split live-verify: cb0 asid->1 failed (rb=0x%llx want=0x%llx cb1_fsr=0x%x)\n",
                  (unsigned long long)rb1, (unsigned long long)asid1, cb1_fsr2);
        return Result::SmmuFailed;
    }
    LOG_INFO(TAG_GPU, GPU_SMMU,
             "smmu split live-verify: cb0 ttbr0 switch asid 1->2->1 ok (rb=0x%llx), cb1_fsr=0x%x\n",
             (unsigned long long)rb1, cb1_fsr2);
    return Result::Ok;
}

} // namespace dagu_gpu
