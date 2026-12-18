/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 GPU host tests — shared harness (Phase 3 domain split).
 *
 * Shared by the four domain TUs (test_smmu.cpp, test_cp.cpp, test_bo.cpp,
 * test_publish.cpp) and by test_main.cpp:
 *   - Check() and the failure counter are defined once in test_main.cpp, only
 *     their declarations live here;
 *   - the fixtures / harness types below are header-only: everything is inline
 *     (or a class/struct definition), so each TU gets its own copy and the
 *     driver objects it links against cannot clash with them;
 *   - the host stand-in for PE_parse_boot_argn is deliberately NOT here: it is
 *     defined exactly once in test_main.cpp (DebugUtil.cpp declares it
 *     extern "C"; a header definition would duplicate it across TUs).
 *   - no assertion or case lives in this header.
 */
#ifndef DAGU_GPU_HOST_TEST_COMMON_H
#define DAGU_GPU_HOST_TEST_COMMON_H

#include "A650Accelerator.h"
#include "A650Abi.h"
#include "A650BoArena.h"
#include "A650Cp.h"
#include "A650Irq.h"
#include "A650IrqShared.h"
#include "A650Layout.h"
#include "A650LogPolicy.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "A650Io.h"
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"
#include "A650PlatformData.h"
#include "A650Power.h"
#include "A650Smmu.h"
#include "A650SmmuFaultDump.h"
#include "A650SmmuPageTable.h"
#include "A650SmmuRegs.h"
#include "A650PtPool.h"
#include "A650Retire.h"
#include "A650StatusPage.h"
#include "A650Memory.h"
#include "DaguTrace.h"
#include "GpuDevice.h"
#include "GpuMock.h"
#include <cstddef>
#include <cstdio>
#include <cstring>

using namespace dagu_gpu;

/* 遥测出口（package/Adreno650/service/A650Publish.cpp）。真实消费方是
 * package/UsbDagu/DaguUsbCdc.cpp 的 weak_import；host 构建里它是强符号，
 * 所以这条用例验的就是串口那行统计的数据源本身。 */
extern "C" void dagu_gpu_get_irq_stats(UINT32 *attached, UINT32 *masked, UINT32 *count,
                                       UINT32 *wakes, UINT32 *sleeps, UINT32 *errs,
                                       UINT32 *hangs, UINT32 *seen);
/* v116 遥测出口（package/Adreno650/service/A650Publish.cpp）：host 构建必须存在、
 * 返回 false 并把每个槽清零（串口行照常打印，不允许打印上一轮的脏值）。 */
extern "C" BOOL dagu_gpu_get_v116_stats(UINT64 *cp_sw, UINT64 *cache_flushes,
                                        UINT64 *cache_skips, UINT64 *retire_jobs,
                                        UINT64 *status_pub, UINT32 *flags);

/* 断言失败计数：唯一的一份定义在 test_main.cpp，四个域 TU 通过 Check() 累加。 */
extern INT32 failures;

/* 断言：失败时打印 "FAIL <what>" 并累加 failures（定义在 test_main.cpp）。 */
VOID Check(BOOL ok, const CHAR8 *what);

/* ---- shared harness (inline: used from more than one domain TU) ---------- */

inline Result FakeMap(VOID *cookie, Window window, ADDRESS, BYTES bytes, volatile UINT8 **base)
{
    static UINT8 storage[(UINT32)Window::Count][0x10000];
    (VOID)cookie;
    if (bytes > sizeof(storage[0])) return Result::MapFailed;
    *base = storage[(UINT32)window];
    return Result::Ok;
}

inline GpuPlatformData CpTestData()
{
    /* 16 字节假 SQE（首 4 字节是 header，LoadSqe 跳过它后逐词回读校验）。 */
    static const UINT8 kFakeSqe[16] = {
        0x01, 0x00, 0x00, 0x00,
        0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc,
    };
    GpuPlatformData data{};
    data.sqe_firmware = kFakeSqe;
    data.sqe_firmware_bytes = sizeof(kFakeSqe);
    return data;
}

inline GpuPlatformData SmmuTestData()
{
    GpuPlatformData data = MockData();
    data.bytes[(UINT32)Window::Smmu] = 0x10000;
    return data;
}

/* ======================================================================== *
 * GAP-22 Phase 1：双 context bank 拆分 + 按需页表池 + 硬件探针
 * ======================================================================== */
inline constexpr UINT32 kSplitId0 = 0x4c017e06u;   /* NUMSMRG = 6、无 EXIDS（真机读回值） */
inline constexpr UINT32 kSplitId1 = 0x20000005u;   /* NUMCB  = 5（ID1[7:0]） */

/* ======================================================================== *
 * GAP-22 Phase 2：每进程（每连接）地址空间
 *   - 跨 bank 全局唯一 ASID + 单调分配器
 *   - 进程表共享内核子树 L1[1]（只读）+ 各自拥有用户窗 L1[2..3]
 *   - Submit 侧 CB0.TTBR0 切换（同 VM 快路径 / 跨 VM drain）
 *   - 单进程只发 TLBIASID，绝不 TLBIALL
 *   - A650BoArena 按 VM 隔离（跨 VM 同 VA 放行、同 VM 重叠仍拒）
 *   - 64 并发与反复 open/close 零泄漏
 * ======================================================================== */

/* 一张"既能当 SMMU、又能当 CP"的寄存器文件：写进去的能读回来（SMMU 编程/回读比对
 * 需要），并且按 CP 的语义回读 rptr/WPTR（A650Cp::Init 的 ME_INIT 存活判据）。
 * 另外记录每条写了什么 —— 这是"CB0.TTBR0 到底被写了几次"与"TLBI 用的是 ASID 还是
 * ALL"唯一能在 host 上观测到的证据。 */
struct Phase2Io final : GpuIo {
    struct Rec {
        Window w;
        UINT32 off;
        UINT32 value;
    };
    std::vector<Rec> regs;
    std::vector<Rec> writes;
    UINT32 last_wptr = 0;
    UINT32 wptr_writes = 0;
    UINT32 diag_reads = 0;
    /* 页表池观测（T1 的"TLBI 先于页表释放"判据）：写 TLBIASID 的那一刻把池里已用表
     * 数量记下来 —— 它必须等于销毁前的值，证明页表页那时还活着。 */
    const GpuSmmu *smmu_probe = nullptr;
    UINT32 tables_at_tlbi = 0xffffffffu;
    /* v116：CP 环内切表的假 CP 执行。真机上 WPTR 一推，CP 取到 0x53 包就把
     * CB0.TTBR0 换成 TTBR0。host 没有 CP，测试在 kick 之前设置"CP 这次会把 CB0
     * 写成什么"：正向 = target（探针应通过）；反向 = 旧内核表（模拟 0x53 被静默
     * 丢弃，探针应 fail-closed）。 */
    BOOL cp_exec_update = false;
    UINT64 cp_exec_ttbr0 = 0;

    Result Map(const GpuPlatformData &) override { return Result::Ok; }
    VOID Unmap() override {}
    UINT32 Read(Window w, UINT32 off) override
    {
        if (w == Window::Gpu && off == regs::kCpRbRptr * 4) return last_wptr;
        if (w == Window::Gpu && off == regs::kCpIntStatus * 4) { ++diag_reads; return 0; }
        /* GMU 窗口恒 0 = AHB 未 fence（WPTR 写一次就成功）。 */
        if (w == Window::Gmu) return 0;
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    VOID Write(Window w, UINT32 off, UINT32 v) override
    {
        writes.push_back({w, off, v});
        if (w == Window::Gpu && off == regs::kCpRbWptr * 4) {
            last_wptr = v;
            ++wptr_writes;
            if (cp_exec_update) {
                /* 一次 kick 只执行一次 0x53（与环里的 9 词包一一对应）。 */
                cp_exec_update = false;
                const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
                Preset(Window::Smmu, cb0 + kCbTtbr0Lo, (UINT32)(cp_exec_ttbr0 & 0xffffffffull));
                Preset(Window::Smmu, cb0 + kCbTtbr0Hi, (UINT32)(cp_exec_ttbr0 >> 32));
            }
        }
        if (w == Window::Smmu && off == SmmuCbOffset(kSmmuCbGpu) + kCbTlbiasid && smmu_probe) {
            tables_at_tlbi = smmu_probe->PtPoolUsedTables();
        }
        for (auto &r : regs) {
            if (r.w == w && r.off == off) { r.value = v; return; }
        }
        regs.push_back({w, off, v});
    }
    VOID Barrier() override {}
    VOID DelayUs(UINT32) override {}

    VOID Preset(Window w, UINT32 off, UINT32 v) { Write(w, off, v); }
    UINT32 Value(Window w, UINT32 off) const
    {
        for (const auto &r : regs) {
            if (r.w == w && r.off == off) return r.value;
        }
        return 0;
    }
    UINT32 CountWrites(Window w, UINT32 off) const
    {
        UINT32 n = 0;
        for (const auto &r : writes) {
            if (r.w == w && r.off == off) ++n;
        }
        return n;
    }
    BOOL WasWritten(Window w, UINT32 off, UINT32 value) const
    {
        for (const auto &r : writes) {
            if (r.w == w && r.off == off && r.value == value) return true;
        }
        return false;
    }
    /* 某次写（最后一次命中的）在写序列里的下标；-1 = 没有。 */
    INT32 LastWriteIndex(Window w, UINT32 off) const
    {
        for (INT32 i = (INT32)writes.size() - 1; i >= 0; --i) {
            if (writes[(size_t)i].w == w && writes[(size_t)i].off == off) return i;
        }
        return -1;
    }
};


inline VOID Phase2PresetSmmu(Phase2Io &io)
{
    io.Preset(Window::Smmu, kSmmuId0, kSplitId0);
    io.Preset(Window::Smmu, kSmmuId1, kSplitId1);
    io.Preset(Window::Smmu, kSmmuId2, 0u);
    io.Preset(Window::Smmu, kSmmuSAcr, kSmmuAcrCacheLock | 0x1u);
    io.Preset(Window::Smmu, kSmmuSCr0, 0xffffffffu);
    io.Preset(Window::Smmu, kSmmuSmrBase, 0xdeadbeefu);
}

/* 一个已经起来的分裂 SMMU（CB0 + CB1 + 上下文使能）。 */
struct Phase2SmmuRig {
    Phase2Io io;
    GpuPlatformData data;
    A650Smmu smmu;

    Phase2SmmuRig() : data(SmmuTestData()), smmu(io, data)
    {
        Phase2PresetSmmu(io);
        (void)smmu.Start();
        (void)smmu.InitContext();
        io.smmu_probe = &smmu;
    }
};

/* 一个已经起来的分裂 SMMU + 一个跑起来的 CP（两者共用同一张寄存器文件，就像真机）。 */
struct Phase2CpRig {
    Phase2Io io;
    GpuPlatformData smmuData;
    GpuPlatformData cpData;
    A650Smmu smmu;
    A650Cp cp;

    Phase2CpRig()
        : smmuData(SmmuTestData()), cpData(CpTestData()), smmu(io, smmuData),
          cp(io, smmu, cpData)
    {
        Phase2PresetSmmu(io);
        (void)smmu.Start();
        (void)smmu.InitContext();
        io.smmu_probe = &smmu;
    }
};

/* ---- domain runners (defined in each test_<domain>.cpp) ------------------ */

VOID RunSmmuTests();
VOID RunCpTests();
VOID RunBoTests();
VOID RunPublishTests();
VOID RunDcvsTests();

#endif /* DAGU_GPU_HOST_TEST_COMMON_H */
