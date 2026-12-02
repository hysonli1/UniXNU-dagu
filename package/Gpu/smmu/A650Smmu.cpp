/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Smmu.h"
#include "DebugUtil/DebugUtil.h"
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLocks.h>
#endif

namespace dagu_gpu {

namespace {
constexpr UINT32 kGr0 = 0x0000;
/* GR1/CB base are documented in the header comment; Start() does not touch
 * CBs on this skip-init platform. */

constexpr UINT32 kSAcr = kGr0 + 0x10;
constexpr UINT32 kSCr0 = kGr0 + 0x00;
constexpr UINT32 kId0 = kGr0 + 0x20;
constexpr UINT32 kId1 = kGr0 + 0x24;
constexpr UINT32 kId2 = kGr0 + 0x28;

constexpr UINT32 kAcrCacheLock = 1u << 26;
constexpr UINT32 kScr0ClientPd = 1u << 0;
constexpr UINT32 kScr0Gfre = 1u << 1;
constexpr UINT32 kScr0Gfie = 1u << 2;
constexpr UINT32 kScr0Gcfgfre = 1u << 4;
constexpr UINT32 kScr0GcfgFie = 1u << 5;
constexpr UINT32 kScr0VmidPne = 1u << 11;
constexpr UINT32 kScr0Ptm = 1u << 12;
constexpr UINT32 kScr0Fb = 1u << 13;
constexpr UINT32 kScr0BsuMask = 3u << 14;
constexpr UINT32 kScr0ShcfgMask = 3u << 22;
constexpr UINT32 kScr0ShcfgNsh = 3u << 22;

/* GAP-10：CB0 基址与 ACTLR 偏移。
 *   GR0 = base+0x0000、GR1(每 bank 的步长) = base+0x1000、CB0 = base+0x8000
 *   CBn.ACTLR = CB 基址 + 0x04（arm-smmu-regs.h: ARM_SMMU_CB_ACTLR）
 *   ACTLR.CPRE = bit1：MMU-500 errata 841119 / 826419（不放在 TLBI 中使共享） */
constexpr UINT32 kCb0 = 0x8000;
constexpr UINT32 kCbActlr = 0x04;
constexpr UINT32 kCbActlrCpre = 1u << 1;
} // namespace

namespace {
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
#ifdef DAGU_GPU_KERNEL
    /* 锁在构造时分配：Map/Unmap 可能在任意线程上下文里被调用，不能在那里做
     * 可能失败分配的懒初始化（失败的锁 = 静默无互斥）。 */
    lock_ = IOLockAlloc();
    if (!lock_) {
        LOG_S_ERROR(TAG_GPU, "smmu", "IOLockAlloc failed: smmu maps will not be serialized\n");
    }
#endif
}

A650Smmu::~A650Smmu()
{
#ifdef DAGU_GPU_KERNEL
    /* 先断 CB0 翻译再还锁：之后不再有人能进来改页表。 */
    if (started_) Stop();
    if (lock_) { IOLockFree(static_cast<IOLock *>(lock_)); lock_ = nullptr; }
#endif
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

Result A650Smmu::Start()
{
    if (!data_.base[(UINT32)Window::Smmu]) return Result::Argument;

    const UINT32 id0 = io_.Read(Window::Smmu, kId0);
    const UINT32 id1 = io_.Read(Window::Smmu, kId1);
    const UINT32 id2 = io_.Read(Window::Smmu, kId2);
    LOG_S_INFO(TAG_GPU, "smmu", "ID0=0x%x ID1=0x%x ID2=0x%x\n", id0, id1, id2);

    UINT32 acr = io_.Read(Window::Smmu, kSAcr);
    acr &= ~kAcrCacheLock;
    io_.Write(Window::Smmu, kSAcr, acr);
    LOG_S_INFO(TAG_GPU, "smmu", "sACR=0x%x (CACHE_LOCK cleared)\n", acr);

    /* Linux arm_smmu_device_reset: clear GFSR, TLBIALLH/NSNH before sCR0. */
    const UINT32 gfsr = io_.Read(Window::Smmu, 0x48);
    io_.Write(Window::Smmu, 0x48, gfsr);
    io_.Write(Window::Smmu, 0x6c, 1);
    io_.Write(Window::Smmu, 0x68, 1);
    LOG_S_INFO(TAG_GPU, "smmu", "reset gfsr=0x%x tlbiall\n", gfsr);

    UINT32 scr0 = io_.Read(Window::Smmu, kSCr0);
    scr0 |= (kScr0Gfre | kScr0Gfie | kScr0Gcfgfre | kScr0GcfgFie);
    scr0 |= (kScr0VmidPne | kScr0Ptm);
    scr0 &= ~kScr0ClientPd;
    scr0 &= ~kScr0Fb;
    scr0 &= ~kScr0BsuMask;
    scr0 &= ~kScr0ShcfgMask;
    scr0 |= kScr0ShcfgNsh;
    io_.Write(Window::Smmu, kSCr0, scr0);
    LOG_S_INFO(TAG_GPU, "smmu", "sCR0 wrote=0x%x read=0x%x\n", scr0, io_.Read(Window::Smmu, kSCr0));

    started_ = true;
    return Result::Ok;
}

Result A650Smmu::Map(UINT64 iova, UINT64 pa, BYTES bytes)
{
    return MapWithBits(iova, pa, bytes, A650SmmuPageTable::kLeafPriv);
}

Result A650Smmu::MapUnpriv(UINT64 iova, UINT64 pa, BYTES bytes)
{
    return MapWithBits(iova, pa, bytes, A650SmmuPageTable::kLeafUnpriv);
}

Result A650Smmu::MapUnprivAttrs(UINT64 iova, UINT64 pa, BYTES bytes,
                                UINT32 writeback, UINT32 shareability)
{
    /* 参数域由 A650BoArena::Map 校验过（wb∈{0,1}、share∈{2,3}），这里再夹一
     * 次掩码：shareability 直接进 SH[9:8]，超界会把叶子写成非法编码。 */
    const UINT64 leaf = A650SmmuPageTable::LeafUnprivFor(writeback ? 1u : 0u, shareability & 3u);
    return MapWithBits(iova, pa, bytes, leaf);
}

Result A650Smmu::MapWithBits(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leaf_bits)
{
    if (!started_) return Result::Argument;
    Result r = vm_.Init();
    if (r != Result::Ok) return r;

    /* F2/F3：页表写 + CB0 TLBI 必须在同一个临界区。否则两个客户端线程的
     * “写叶子 → 刷 TLB” 会交错：A 写完叶子、B 的旧条目还在 TLB 里，B 那一侧
     * 依然命中旧表结果；反过来 B 的 TLBI 也会把 A 刚写完的条目当旧值丢掉。
     * 锁内**只有**内存写与 MMIO 读写，分配已在 vm_.Init()（页表池）里做完。 */
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    r = vm_.Map(iova, pa, bytes, leaf_bits);
    if (r != Result::Ok) { unlock(); return r; }

    /* 映射要在 SCTLR 使能之后也安全：SMMU 的 walk 是 Non-Cacheable，而新建的
     * L2/L3 与叶子是 CPU 用可缓存 VA 写的。若不做 clean + TLBI，walk 可能读到
     * 0 或旧值（CP 的三块就是在 InitContext 之后才映射的）。
     * 启用前的映射也走这里，等于多做一次，可接受。 */
    {
        /* 回读根表身份和 L1[iova>>30]，用来确认 Map 写的表 == 硬件使用的表。
         * ★ 这里原来有一句 `r[0x1fe] = 0xA5A5A5A500000000ull | iova;` 的调试写入：
         * 它把**根表 0x1fe 槽**（L1 index 510，与任何 GPU iova 无关）写成垃圾值，
         * 同时是一个无保护的共享写点（1 MiB 以上 IOVA 一撞上就变成野表指针）。
         * 已删除；诊断所需的链路信息 Describe() 自己会打。 */
        UINT64 dl1 = 0, dl2 = 0, dl3 = 0;
        const UINT64 root_pa = vm_.RootPa();
        const UINT64 *root = vm_.Root();
        const UINT64 root0 = root ? root[0] : 0;
        (void)vm_.Describe(iova, &dl1, &dl2, &dl3);
        LOG_S_INFO(TAG_GPU, "smmu",
                   "map iova=0x%llx leaf=0x%llx root_pa=0x%llx root[0]=0x%llx l1=0x%llx l2=0x%llx l3=0x%llx\n",
                   (unsigned long long)iova, (unsigned long long)leaf_bits,
                   (unsigned long long)root_pa,
                   (unsigned long long)root0, (unsigned long long)dl1,
                   (unsigned long long)dl2, (unsigned long long)dl3);
    }
    if (context_ready_) {
        const Result flushed = vm_.Flush();
        if (flushed != Result::Ok) { unlock(); return flushed; }
        /* ARM_SMMU_CB_S1_TLBIALL = 0x618（arm-smmu-regs.h:185）——
         * 之前写成 cb+0x18 是个空地址，TLBI 从未执行过，导致映射变更后
         * 硬件一直用缓存的旧走表结果（表现为"内存里 AF=1、硬件报 AF=0"）。 */
        io_.Write(Window::Smmu, kCb0 + 0x618, 1u);  /* CB0 TLBIALL */
        io_.Barrier();
        io_.Write(Window::Smmu, kCb0 + 0x7f0, 0u);  /* TLBSYNC */
        io_.Barrier();
    }
    unlock();
    return Result::Ok;
}

VOID A650Smmu::Unmap(UINT64 iova, BYTES bytes)
{
    if (!started_ || !bytes) return;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };
    if (vm_.Unmap(iova, bytes) != Result::Ok) { unlock(); return; }
    if (context_ready_) {
        /* 与 MapWithBits 相同的两条要求：页表要 clean 到 PoC，硬件缓存要走表结果作废。 */
        if (vm_.Flush() == Result::Ok) {
            io_.Write(Window::Smmu, kCb0 + 0x618, 1u);   /* CB0 TLBIALL */
            io_.Barrier();
            io_.Write(Window::Smmu, kCb0 + 0x7f0, 0u);   /* TLBSYNC */
            io_.Barrier();
        }
    }
    unlock();
    LOG_S_INFO(TAG_GPU, "smmu", "unmap iova=0x%llx bytes=0x%llx\n",
               (unsigned long long)iova, (unsigned long long)bytes);
}

Result A650Smmu::VerifySmrWritable(UINT32 idx)
{
    if (!started_ || idx >= 8) return Result::Argument;
    const UINT32 off = 0x800 + idx * 4;
    const UINT32 probe = 0x840007ffu;   /* VALID | sid 0x7ff | mask 0x400 */
    const UINT32 old = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, probe);
    const UINT32 rb = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, old);
    const UINT32 restored = io_.Read(Window::Smmu, off);
    LOG_S_INFO(TAG_GPU, "smr", "SMR[%u] old=0x%x wrote=0x%x read=0x%x restored=0x%x\n",
               idx, old, probe, rb, restored);
    return rb == probe ? Result::Ok : Result::SmmuFailed;
}

Result A650Smmu::VerifyS2crWritable(UINT32 idx)
{
    if (!started_ || idx >= 8) return Result::Argument;
    const UINT32 off = 0xc00 + idx * 4;
    const UINT32 probe = 0x300u;   /* TRANS, CB0, SHCFG_NSH */
    const UINT32 old = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, probe);
    const UINT32 rb = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, old);
    LOG_S_INFO(TAG_GPU, "smr", "S2CR[%u] old=0x%x wrote=0x%x read=0x%x restored=0x%x\n",
               idx, old, probe, rb, io_.Read(Window::Smmu, off));
    return rb == probe ? Result::Ok : Result::SmmuFailed;
}

Result A650Smmu::VerifySmrWithTbuHalt()
{
    if (!started_) return Result::Argument;
    const Window tbus[2] = {Window::Tbu0, Window::Tbu1};
    for (Window w : tbus) {
        const UINT32 ctl = io_.Read(w, 0x0);
        io_.Write(w, 0x0, ctl | (1u << 16));
        BOOL ack = false;
        for (UINT32 i = 0; i < 100; i++) {
            if (io_.Read(w, 0x20) & (1u << 1)) { ack = true; break; }
            io_.DelayUs(10);
        }
        LOG_S_INFO(TAG_GPU, "smr", "TBU %s halt ctl=0x%x ack=%u\n",
                   w == Window::Tbu0 ? "0" : "1", ctl, ack);
    }
    const UINT32 off = 0x800;
    const UINT32 probe = 0x840007ffu;
    const UINT32 old = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, probe);
    const UINT32 rb = io_.Read(Window::Smmu, off);
    io_.Write(Window::Smmu, off, old);
    for (Window w : tbus) {
        const UINT32 ctl = io_.Read(w, 0x0);
        io_.Write(w, 0x0, ctl & ~(1u << 16));
    }
    LOG_S_INFO(TAG_GPU, "smr", "TBU halted SMR[0] old=0x%x wrote=0x%x read=0x%x\n",
               old, probe, rb);
    return rb == probe ? Result::Ok : Result::SmmuFailed;
}

Result A650Smmu::LinuxStyleProbe()
{
    if (!started_) return Result::Argument;
    const UINT32 id0 = io_.Read(Window::Smmu, kId0);
    const UINT32 id1 = io_.Read(Window::Smmu, kId1);
    const UINT32 id2 = io_.Read(Window::Smmu, kId2);
    LOG_S_INFO(TAG_GPU, "smmu", "linux-flow IDs: 0x%x 0x%x 0x%x\n", id0, id1, id2);

    /* handoff: 只读 SMR/S2CR。 */
    for (UINT32 i = 0; i < 6; i++) {
        LOG_S_INFO(TAG_GPU, "smmu", "handoff SMR[%u]=0x%x S2CR[%u]=0x%x\n",
                   i, io_.Read(Window::Smmu, 0x800 + i * 4),
                   i, io_.Read(Window::Smmu, 0xc00 + i * 4));
    }

    /* Linux arm_smmu_device_reset: GFSR / TLBI / sCR0。 */
    const UINT32 gfsr = io_.Read(Window::Smmu, 0x48);
    io_.Write(Window::Smmu, 0x48, gfsr);
    io_.Write(Window::Smmu, 0x6c, 1);   /* TLBIALLH */
    io_.Write(Window::Smmu, 0x68, 1);   /* TLBIALLNSNH */
    UINT32 scr0 = io_.Read(Window::Smmu, 0x0);
    scr0 |= (1u << 1) | (1u << 2) | (1u << 4) | (1u << 5) | (1u << 11) | (1u << 12);
    scr0 &= ~((1u << 0) | (1u << 13));
    io_.Write(Window::Smmu, 0x0, scr0);
    LOG_S_INFO(TAG_GPU, "smmu", "linux-flow gfsr=0x%x sCR0 wrote=0x%x read=0x%x\n",
               gfsr, scr0, io_.Read(Window::Smmu, 0x0));

    /* attach 风格：SMR 先写再读，S2CR 后写再读。 */
    static const struct { UINT32 sid, mask; } streams[] = {{0, 0x401}, {2, 0x400}, {4, 0x400}, {5, 0x400}};
    for (UINT32 i = 0; i < 4; i++) {
        const UINT32 smr = (1u << 31) | streams[i].sid | (streams[i].mask << 16);
        io_.Write(Window::Smmu, 0x800 + i * 4, smr);
        const UINT32 rb = io_.Read(Window::Smmu, 0x800 + i * 4);
        const UINT32 s2cr = (0u << 16) | 0u | (3u << 8);
        io_.Write(Window::Smmu, 0xc00 + i * 4, s2cr);
        LOG_S_INFO(TAG_GPU, "smmu", "attach[%u] SMR wrote=0x%x read=0x%x S2CR read=0x%x\n",
                   i, smr, rb, io_.Read(Window::Smmu, 0xc00 + i * 4));
        if (rb != smr) return Result::SmmuFailed;
    }
    return Result::Ok;
}

VOID A650Smmu::Stop()
{
    if (!started_) return;
    io_.Write(Window::Smmu, 0x8000, 0);   /* CB0 SCTLR.M=0 */
    started_ = false;
    LOG_S_INFO(TAG_GPU, "smmu", "CB0 translation disabled\n");
}

Result A650Smmu::Describe(UINT64 iova, UINT64 *leaf)
{
    if (!leaf) return Result::Argument;
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    const Result r = vm_.Describe(iova, &l1, &l2, &l3);
    *leaf = l3;
    /* 把三级链路一起打出来：哪一级是 0，就是哪一级没写/没挂接。 */
    LOG_S_INFO(TAG_GPU, "smmu", "describe 0x%llx: root_pa=0x%llx l1=0x%llx l2=0x%llx l3=0x%llx\n",
               (unsigned long long)iova, (unsigned long long)vm_.RootPa(),
               (unsigned long long)l1, (unsigned long long)l2, (unsigned long long)l3);
    {
        UINT64 w[9] = {0};
        const UINT64 base = (iova & ~0xfffull) & ~0x1ff000ull;   /* 该 L3 覆盖的 2MB 基址 */
        (void)vm_.DumpL3Range(iova, 0, 9, w);
        const UINT64 *rp = vm_.Root();
        LOG_S_INFO(TAG_GPU, "smmu", "root ptr=%p pa=0x%llx [0]=0x%llx [1]=0x%llx [2]=0x%llx [0x1fe]=0x%llx\n",
                   (const void *)rp, (unsigned long long)vm_.RootPa(),
                   (unsigned long long)(rp ? rp[0] : 0),
                   (unsigned long long)(rp ? rp[1] : 0),
                   (unsigned long long)(rp ? rp[2] : 0),
                   (unsigned long long)(rp ? rp[0x1fe] : 0));
        LOG_S_INFO(TAG_GPU, "smmu",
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

VOID A650Smmu::Mark(const CHAR8 *what)
{
    LOG_S_INFO(TAG_GPU, "mark", "%s\n", what);
    if (breakpoint_) {
        for (;;) DebugUtil::spin(true, (CHAR8 *)what);
    }
}

/* CB0 局部 TLBIALL + TLBSYNC（无锁）。TLBIALL 是“本上下文全部”失效，与 ASID 无关。
 * 调用约束：
 *   - InitContext 里调用：此时 context_ready_ 尚未置位，不可能有并发 Map/Unmap；
 *   - Map/Unmap 里**不用**它，而是把同样的 MMIO 序列直接内联在已持有的临界区里，
 *     否则就会变成“持锁再取一把非递归 IOLock”的自死锁。 */
VOID A650Smmu::TlbiAllCb0(UINT32 *status_out)
{
    io_.Write(Window::Smmu, kCb0 + 0x618, 1u);                 /* TLBIALL */
    io_.Barrier();
    io_.Write(Window::Smmu, kCb0 + 0x7f0, 0u);                  /* TLBSYNC */
    io_.Barrier();
    /* TLBSTATUS.SACTIVE(bit0) 必须落 0，否则同步没完成。 */
    UINT32 st = 0;
    for (UINT32 i = 0; i < 100; i++) {
        st = io_.Read(Window::Smmu, kCb0 + 0x7f4);
        if ((st & 1u) == 0u) break;
        io_.DelayUs(10);
    }
    if (status_out) *status_out = st;
}

Result A650Smmu::InitContext()
{
    if (!started_ || !vm_.RootPa()) return Result::Argument;

    const UINT32 id0 = io_.Read(Window::Smmu, kId0);
    const UINT32 id2 = io_.Read(Window::Smmu, kId2);
    const UINT32 vtcr = VtcrFromId2(id2);
    if (!vtcr) return Result::Argument;

    /* SMR/S2CR 一律按 **索引 = StreamID** 写，与 vendor 二进制逐条对齐：
     *   arm-smmu-regs.h: GR0_SMR(n)=0x800+4n、GR0_S2CR(n)=0xC00+4n
     *   vendor DT: gfx3d_user iommus <&kgsl_smmu 0x0 0x401>（SID 0, mask 0x401）
     *              gmu_user    iommus <&kgsl_smmu 0x4 0x400>（SID 4, mask 0x400）
     *              gmu_kernel  iommus <&kgsl_smmu 0x5 0x400>（SID 5, mask 0x400）
     *   arm-smmu.c:2861 arm_smmu_write_smr: SMR = id | mask<<16，非 EXIDS 时置 VALID(bit31)
     *   arm-smmu.c:2871 arm_smmu_write_s2cr: type<<16 | cbndx | SHCFG_NSH<<8，
     *                                        EXIDS && TRANS 时置 EXIDVALID(bit10)
     * 索引写成 0/1/2 在匹配模式下也能命中，但那时 SMR 槽位与 SID 不对应，
     * 读回无法与 vendor 对照；这里按 vendor 的 索引=SID 落。 */
    const BOOL exids = (id0 & (1u << 8)) != 0;
    /* arm-smmu.c:5411 size = (id0 >> ID0_NUMSMRG_SHIFT) & ID0_NUMSMRG_MASK；
     * 实测 ID0=0x4c017e06 → 6，与 dmesg "6 register groups" 一致，是**个数**不是 n-1。 */
    const UINT32 num_smr = id0 & 0xffu;
    if (!num_smr) return Result::Argument;   /* 与 arm-smmu.c:5414 一致：无 SMR 直接失败 */
    UINT32 trans_cb0 = (0u << 16) | 0u | (0u << 8);         /* type=TRANS, cbndx=0, SHCFG=0 */
    if (exids) trans_cb0 |= (1u << 10);                     /* EXIDVALID */

    /* 先清成"不匹配"：SMR=0（VALID 未置位），S2CR=FAULT(=2)。
     * 注意不能写 TYPE=BYPASS：同 SoC 家族固件上 BYPASS 的 S2CR 读回是 FAULT
     * （参考项目 SmmuBypass.h:4-5 明确记录），写 BYPASS 只会让人误判。 */
    const UINT32 fault = (2u << 16) | (0u << 8);
    for (UINT32 i = 0; i < num_smr; i++) {
        io_.Write(Window::Smmu, 0x800 + i * 4, 0u);
        io_.Write(Window::Smmu, 0xc00 + i * 4, fault);
    }

    /* GMU 的两条流必须**按精确匹配**登记，并且两路 TBU 变体都要覆盖：
     * DT 里 gmu_user/gmu_kernel 是 <&kgsl_smmu 4/5 0x400>，那个 0x400 是
     * **TBU 选择位**（gfx_0_tbu 0x0..0x3ff、gfx_1_tbu 0x400..0x7ff），
     * 不是 SMR 的匹配掩码（SMMU-500 的 SMR.MASK 只有 5 位，写 0x400<<16
     * 落在 bit26，硬件根本不解释它）。所以同一个流会以 4 和 0x404、
     * 5 和 0x405 两种 ID 出现，两种都得有 SMR 才能命中；漏掉 0x404/0x405
     * 时 GMU 的访存不会被任何 SMR 匹配 → 直接 abort，CM3 拿不到数据、
     * 整条 AHB 挂住，表现就是释放 CM3 的那条写永远不返回。
     * 参考项目同样把 DT 的 mask 展开成多条 exact route（GPU: 0,1,0x400,0x401；
     * GMU: 5,0x405）。 */
    /* 6 条路由填满 6 个 SMR 槽（ID0 & 0xff = 6），与参考实现一致：
     *   GPU 侧 gfx3d_user/gfx3d_secure：SID 0、1 以及它们的 TBU1 变体 0x400、0x401
     *   GMU 侧 gmu_kernel：SID 5 及其 TBU1 变体 0x405
     * 关键：CP 的 SQE 取指走 GPU 侧 SID。只登记 GMU 流时，CP 一启动
     * （CP_SQE_CNTL=1 后立刻开始取微码）就没有任何 SMR 匹配 → abort，
     * 总线挂住、整机重启。这正是"写 CP_SQE_CNTL 之后死机"的原因。
     * 全部指向同一个 CB0：我们用一张页表覆盖 GPU 与 GMU 的全部区域。 */
    const UINT32 routes[] = {0, 0x400, 1, 0x401, 5, 0x405};
    const UINT32 route_count = sizeof(routes) / sizeof(routes[0]);
    for (UINT32 i = 0; i < route_count; i++) {
        if (i >= num_smr) break;
        UINT32 smr = routes[i];                  /* mask = 0：精确匹配 */
        if (!exids) smr |= (1u << 31);           /* SMR_VALID */
        io_.Write(Window::Smmu, 0x800 + i * 4, smr);
        io_.Write(Window::Smmu, 0xc00 + i * 4, trans_cb0);
    }
    LOG_S_INFO(TAG_GPU, "smmu", "routes: GPU 0/400/1/401 + GMU 5/405 -> CB0 (%u of %u slots)\n",
               route_count, num_smr);

    /* CBAR/CBA2R：CB0 用 Type=1（stage-1 翻译 + stage-2 bypass），
     * 与 ArmSmmu4K kit 的 0x1f300 一致（BPSHCFG=NSH、S1_MEMATTR=0xF）。 */
    io_.Write(Window::Smmu, 0x1000 + 0 * 4, 0x0001f300u);
    io_.Write(Window::Smmu, 0x1800 + 0 * 4, 1u);              /* CBA2R: RW64 */
    const UINT32 cb = 0x8000;

    /* ------------------------------------------------------------------
     * 这条 SMMU 没有 stage-2：ID0.S2TS(bit29)=0、ID1.NUMS2CB[23:16]=0，
     * 所有 bank 都是 S1-only。之前按 stage-2 写（CBAR.Type=0 + VTCR +
     * stage-2 叶子）会被硬件当 stage-1 解释：叶子 AP=0b11 在 stage-1 是
     * **只读**，GMU 往 0x60000000 的写立刻 permission fault，CFCFG=0 时
     * abort 而不是复位保留，CM3 的 AHB 访问拿不到应答 → GMU 把 AHB 从端口
     * 堵死 → 释放 CM3 的那条写永远不返回。
     *
     * 现在按 stage-1 编，字段与 ArmSmmu4K kit / 同型机工作实现逐位一致：
     *   CBAR = 0x1F300  Type=1 (S1_TRANS_S2_BYPASS), BPSHCFG=NSH, S1_MEMATTR=0xF
     *   TCR2 = 0x38011  (bit4=1, PS=1 → 36 位输出)
     *   TCR  = 0x80802020 (TG0=4K, T0SZ=32, SH0=outer, IRGN0=ORGN0=NC, EPD1=1)
     *   MAIR0= 0xFF44   (attr0 = 0x44 = Normal Non-Cacheable；叶子 AttrIndx=0)
     *   TTBR0= ASID<<48 | RootPa
     *   SCTLR= 0x1167   (M|TRE|AFE|CFIE|CFRE|HUPCF|ASIDPNE, CFCFG=0 no-stall)
     * 写入顺序：TCR2 → TCR → TTBR0 → MAIR → SCTLR，最后 CB 局部 TLBIALL。 */
    io_.Write(Window::Smmu, cb + 0x10, 0x00038011u);          /* TCR2 */
    io_.Write(Window::Smmu, cb + 0x30, 0x80802020u);          /* TCR (stage-1) */

    const UINT64 kAsid = 1ull;
    const UINT64 ttbr0 = (kAsid << 48) | vm_.RootPa();
    io_.Write(Window::Smmu, cb + 0x20, (UINT32)ttbr0);
    io_.Write(Window::Smmu, cb + 0x24, (UINT32)(ttbr0 >> 32));
    io_.Write(Window::Smmu, cb + 0x28, (UINT32)(kAsid << 16)); /* TTBR1 low: ASID 在 [63:48] */
    io_.Write(Window::Smmu, cb + 0x2c, (UINT32)(kAsid >> 16)); /* TTBR1 high: ASID[63:48] */
    /* MAIR0 = 0x0000ff44（**小端字节序**）：字节 0 = 0x44 → Attr0 = Normal NC，
     * 字节 1 = 0xFF → Attr1 = Normal WB-RW-Alloc。叶子 AttrIndx=0 取 NC、
     * AttrIndx=1 取 WB-RWA（见 A650SmmuPageTable::LeafUnprivFor / GAP-10）。
     * 不要把它当 0x00ff4400 去理解：那是把字节 0/1 读反了。 */
    io_.Write(Window::Smmu, cb + 0x38, 0x0000ff44u);          /* MAIR0 */
    /* 启用前把页表清到 PoC：walk 是 Non-Cacheable，表却是可缓存写给内存的。 */
    {
        const Result flushed = vm_.Flush();
        if (flushed != Result::Ok) {
            LOG_S_ERROR(TAG_GPU, "smmu", "page table flush failed\n");
            return flushed;
        }
    }
    io_.Write(Window::Smmu, cb + 0x3c, 0u);                   /* MAIR1 */
    io_.Barrier();

    /* CB0 FSR 是 W1C 粘滞位（TF=bit1/AFF=bit2/PF=bit3/EF=bit4/...），
     * 不清会一直看到旧故障——之前"故障字段逐字不变"就是这个原因。 */
    io_.Write(Window::Smmu, cb + 0x58, 0xffffffffu);
    io_.Barrier();

    /* 叶子必须已经进内存（walk 用的是 Normal NC 外共享，不需要额外 clean）。 */
    /* ---- GAP-10：清 CB0.ACTLR.CPRE（MMU-500 errata 841119 / 826419）----
     * 顺序与同型机（SM8250 / TB-J716F）硬件实测通过的实现逐条对齐：
     *   J716fA650GpuContext.cpp:123-142 —— 程序完整个 CB 映像，启用 SCTLR，然后
     *   read ACTLR(+0x04) → write(ACTLR & ~2) → barrier → readback → TLBIALL + TLBSYNC。
     * 所以 CPRE 必须在 SCTLR.M=1 之后清，再用 TLBI 把已经走赢的旧翻译全部作废
     * （CPRE 不在 TLBI 范围内生效，不配 TLBI 就只是写了个寄存器位，硬件行为不变）。
     * 这一步是 WB 叶子（AttrIndx=1）可缓存一致性的一部分：CPRE 行为与回写属性
     * 叠在一起时，设备侧可能看不到 CPU 回写刷出去的脏行。 */
    io_.Write(Window::Smmu, cb + 0x00, 0x00001167u);          /* SCTLR */
    io_.Barrier();
    {
        const UINT32 actlr = io_.Read(Window::Smmu, cb + kCbActlr);
        io_.Write(Window::Smmu, cb + kCbActlr, actlr & ~kCbActlrCpre);
        io_.Barrier();
        const UINT32 after = io_.Read(Window::Smmu, cb + kCbActlr);
        LOG_S_INFO(TAG_GPU, "smmu", "CB0 ACTLR 0x%x -> 0x%x (CPRE bit1 cleared)\n", actlr, after);
        if (after & kCbActlrCpre) {
            /* 不致命（同型机上也有写不进去的情形），但必须可见：WB 叶子一致性
             * 再出问题时，这里就是第一个要看的现场。 */
            LOG_S_ERROR(TAG_GPU, "smmu", "CB0 ACTLR.CPRE still set after write: 0x%x\n", after);
        }
    }
    /* CB0 局部 TLBIALL + TLBSYNC：换表 / 改 ACTLR 后必须失效旧 TLB。 */
    {
        UINT32 st = 0;
        TlbiAllCb0(&st);
        LOG_S_INFO(TAG_GPU, "smmu", "tlbi sync status=0x%x\n", st);
    }
    context_ready_ = true;

    LOG_S_INFO(TAG_GPU, "smmu", "ctx: cbar=0x%x tcr=0x%x ttbr0=0x%llx sctlr=0x%x\n",
               io_.Read(Window::Smmu, 0x1000), io_.Read(Window::Smmu, cb + 0x30),
               (unsigned long long)(((UINT64)io_.Read(Window::Smmu, cb + 0x24) << 32) |
                                    io_.Read(Window::Smmu, cb + 0x20)),
               io_.Read(Window::Smmu, cb + 0x00));
    return Result::Ok;
}

} // namespace dagu_gpu
