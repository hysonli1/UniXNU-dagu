/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650Cp.h"
#include "A650Pm4.h"

#include "A650Layout.h"
#include "A650Regs.h"
#include "A650SmmuRegs.h"
#include "A650Hwcg.h"
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"

#ifndef DAGU_GPU_KERNEL
/* host 构建的缓冲区是按页对齐的 posix_memalign（见 AllocBuffer）：需要 <cstdlib> 与
 * <cstring>。内核构建走 IOMallocContiguous，不需要这两个头。 */
#include <cstdlib>
#include <cstring>
#endif

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
/* PE_parse_boot_argn：内核启动参数解析（pexpert/pexpert.h:347）。GPU 侧其余开关
 * （dagu-gpu-start / -selftest / -irq）也用同一个入口；声明放在 IOKit 头之后，
 * 因为 boolean_t 来自 mach 头。host 构建没有 PExports，绝不引用。 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <arm/caches_internal.h>
/* 签名必须与 pexpert.h **逐字相同**（boolean_t 返回值、int 长度）：IOKit 头会把
 * pexpert.h 拉进来，extern "C" 下参数相同而返回值不同不能重载，会直接编译失败。 */
extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {

namespace {

/* 寄存器偏移与 IOVA 布局统一放在 include/A650Regs.h、include/A650Layout.h。 */
using regs::kCpRbBase;
using regs::kCpRbBaseHi;
using regs::kCpRbCntl;
using regs::kCpRbRptrAddr;
using regs::kCpRbRptrAddrHi;
using regs::kCpRbRptr;
using regs::kCpRbWptr;
using regs::kCpSqeInstrBase;
using regs::kCpSqeInstrBaseHi;
using regs::kCpSqeCntl;
using regs::kCpMemPoolSize;
using regs::kCpRoqThresholds1;
using regs::kCpRoqThresholds2;
using regs::kCpAhbCntl;
using regs::kCpAprivCntl;
using regs::kRbbmInt0Mask;
using regs::kRbbmInt0Status;
using regs::kRbbmInterfaceHangIntCntl;
using regs::kRbbmStatus;
using regs::kCpIntStatus;
using regs::kCpHwFault;
using regs::kRbbmGbifHalt;
using regs::kGpuGbifHalt;

/* hw_init 新增段（P0-1：复刻 J716fA650Cp.c a650_hw_init 的硬件验证顺序） */
using regs::kRbbmSecvidTsbCntl;
using regs::kRbbmSecvidTsbTrustedBase;
using regs::kRbbmSecvidTsbTrustedSize;
using regs::kRbbmGbifClientQosCntl;
using regs::kRbbmPerfctrCntl;
using regs::kRbbmPerfctrGpuBusyMasked;
using regs::kGbifQsbSide0;
using regs::kGbifQsbSide3;
using regs::kUcheModeCntl;
using regs::kUcheWriteRangeMax;
using regs::kUcheWriteThruBase;
using regs::kUcheTrapBase;
using regs::kUcheCacheWays;
using regs::kUcheFilterCntl;
using regs::kUcheClientPf;
using regs::kPcDbgEcoCntl;
using regs::kRbNcModeCntl;
using regs::kTpl1NcModeCntl;
using regs::kSpNcModeCntl;
using regs::kTpl1BicubicWeights0;
using regs::kCpProtectCntl;
using regs::kCpProtectBase;
using regs::kCpPerfctrCpSel0;
using regs::kGmuAoGmuCxBusyMask;
using regs::kGmuPwrCntEnable;
using regs::kGmuPwrCntSel0;
using layout::kSqeIova;
using layout::kSqeBytes;
using layout::kRingIova;
using layout::kRingBytes;
using layout::kMemptrsIova;
using layout::kMemptrsBytes;
using layout::kScratchIova;
using layout::kScratchBytes;

/* ---- hw_init 写入值（Linux adreno_a6xx.c / a6xx_gpu.c，与同型机实现交叉验证） ---- */
/* a6xx 的 CP_ME_INIT mask（上游 a6xx_gpu.c:254-278）。**不要**用 vendor 的
 * 0x14B —— 那是 a7xx 11 词版，bit8=REGISTER_INIT_LIST_WITH_SPINLOCK 会让 ME
 * 去 IOVA 0 读寄存器初始化表。 */
constexpr UINT32 kMeInitMask        = 0x2fu;
constexpr UINT32 kMeInitOpcode      = 0x48;
constexpr UINT32 kMeInitPayload     = 8;
/* 32K ring（BUFSZ=12、BLKSZ=2）：**不 OR NO_UPDATE(bit27)**。本机 vendor 内核
 * 写的就是 0x20C —— a650 features 0x2132A0 bit21 置位表示 APRIV 生效。 */
constexpr UINT32 kCpRbCntlA650      = 0x20Cu;
constexpr UINT32 kCpMemPoolWords    = 128;
constexpr UINT32 kCpAprivA650       = 0x6Eu;
/* A6XX_INT_MASK（adreno_a6xx.c:1425-1438）逐位等价 = 0x13D0E3C2。
 * 曾错写成 0x03D0E242（多 6/14、少 7/8/28），与 irq/ 侧的掩码不一致；
 * 现在两处都从 regs/ 的位定义推导，见 irq/A650Irq.cpp。 */
constexpr UINT32 kRbbmIntMaskA650   = 0x13D0E3C2u;
/* 挂死检测门限：bit30 = enable，低 21 位 = hang_detect_cycles。
 * 与同型机 j716f（J716fA650Cp.c:420）一致取 0x1fffff（~6.9ms@305MHz，避免 0x3ffff≈0.8ms
 * 在大分辨率 1600×2560 首帧绘制时过早触发 HANG_DETECT）。 */
constexpr UINT32 kHangDetectCycles  = 0x1fffffu;

/* ---- hw_init 新增段的具体取值（全部来自 J716fA650Cp.c:370-450 的 a650_hw_init，
 * 并与 Linux a6xx_gpu.c a6xx_hw_init / a6xx_rb_start 逐条对照） ---- */
/* 12 个 *_ADDR_MODE_CNTL：写 1 = 该块使用 AddrMode。顺序与参考实现一致。 */
constexpr UINT32 kAddrModeCntl[12] = {
    regs::kAddrModeCntl0,  regs::kAddrModeCntl1,  regs::kAddrModeCntl2,  regs::kAddrModeCntl3,
    regs::kAddrModeCntl4,  regs::kAddrModeCntl5,  regs::kAddrModeCntl6,  regs::kAddrModeCntl7,
    regs::kAddrModeCntl8,  regs::kAddrModeCntl9,  regs::kAddrModeCntl10, regs::kAddrModeCntl11,
};
constexpr UINT32 kGbifQsbSideValue    = 0x00071620u;
constexpr UINT32 kRbbmGbifQosValue    = 0x3u;
/* UCHE：地址上限写全 1 段（0x0001FFFF_FFFFFFC0 / 0x0001FFFF_FFFFF000）= 关掉 L2 bypass。 */
constexpr UINT64 kUcheWriteRangeMaxV  = 0x0001FFFFFFFFFFC0ull;
constexpr UINT64 kUcheTrapBaseV       = 0x0001FFFFFFFFF000ull;
constexpr UINT64 kUcheWriteThruBaseV  = 0x0001FFFFFFFFF000ull;
constexpr UINT32 kUcheFilterCntlV     = 0x0804u;
constexpr UINT32 kUcheCacheWaysV      = 4u;
constexpr UINT32 kUcheModeCntlV       = 3u << 21;
constexpr UINT32 kUcheClientPfV       = 1u;
constexpr UINT32 kPcDbgEcoCntlV       = 0x00300200u;
/* UBWC（HBB = 0x10 = 16 KiB）：RB / TPL1 / SP 三块必须一起配，缺一块 = 带宽爆表或花屏。 */
constexpr UINT32 kRbNcModeCntlV       = 0x816u;
constexpr UINT32 kTpl1NcModeCntlV     = 0x6u;
constexpr UINT32 kSpNcModeCntlV       = 0x26u;
constexpr UINT32 kBicubicWeights[5]   = {0x00000000u, 0x3FE05FF4u, 0x3FA0EBEEu, 0x3F5193EDu, 0x3F0243F0u};
constexpr UINT32 kGmuCxBusyMaskV      = 0xFF000000u;
constexpr UINT32 kGmuPwrCntSel5       = 1u << 5;
/* bit0 = 地址比较使能、bit1 = 写保护、bit3 = 读保护（参考实现同值）。 */
constexpr UINT32 kCpProtectCntlV      = (1u << 0) | (1u << 1) | (1u << 3);

/* ---- CP_PROTECT 表（Linux v6.6 a650_protect / J716fA650Cp.c:15-18,58-71，39 项） ----
 * 编码：bits[17:0] = 起始 dword、bits[31:18] = 覆盖长度、bit31 = 禁止读（NORDWR
 * 在 RDONLY 之上再置 bit31）。前 38 项写 CP_PROTECT_BASE+0..37，第 39 项写 +47。
 * 这不是“安全加固”：A650 的 CP 写寄存器列表（如 SUBMIT 前的 UCHE 配置）要能跑
 * 就必须先有保护表（Linux 同样无条件下发），否则 CP_SQE 报 opcode/protect 错误。 */
constexpr UINT32 kA650ProtectRdonly(UINT32 reg, UINT32 len)
{
    return ((len & 0x3fffu) << 18) | (reg & 0x3ffffu);
}
constexpr UINT32 kA650ProtectNordwr(UINT32 reg, UINT32 len)
{
    return (1u << 31) | kA650ProtectRdonly(reg, len);
}
constexpr UINT32 kA650Protect[39] = {
    kA650ProtectRdonly(0x00000, 0x04FF), kA650ProtectRdonly(0x00501, 0x0005), kA650ProtectRdonly(0x0050B, 0x02F4),
    kA650ProtectNordwr(0x0050E, 0x0000), kA650ProtectNordwr(0x00510, 0x0000), kA650ProtectNordwr(0x00534, 0x0000),
    kA650ProtectNordwr(0x00800, 0x0082), kA650ProtectNordwr(0x008A0, 0x0008), kA650ProtectNordwr(0x008AB, 0x0024),
    kA650ProtectRdonly(0x008DE, 0x00AE), kA650ProtectNordwr(0x00900, 0x004D), kA650ProtectNordwr(0x0098D, 0x0272),
    kA650ProtectNordwr(0x00E00, 0x0001), kA650ProtectNordwr(0x00E03, 0x000C), kA650ProtectNordwr(0x03C00, 0x00C3),
    kA650ProtectRdonly(0x03CC4, 0x1FFF), kA650ProtectNordwr(0x08630, 0x01CF), kA650ProtectNordwr(0x08E00, 0x0000),
    kA650ProtectNordwr(0x08E08, 0x0000), kA650ProtectNordwr(0x08E50, 0x001F), kA650ProtectNordwr(0x08E80, 0x027F),
    kA650ProtectNordwr(0x09624, 0x01DB), kA650ProtectNordwr(0x09E60, 0x0011), kA650ProtectNordwr(0x09E78, 0x0187),
    kA650ProtectNordwr(0x0A630, 0x01CF), kA650ProtectNordwr(0x0AE02, 0x0000), kA650ProtectNordwr(0x0AE50, 0x032F),
    kA650ProtectNordwr(0x0B604, 0x0000), kA650ProtectNordwr(0x0B608, 0x0007), kA650ProtectNordwr(0x0BE02, 0x0001),
    kA650ProtectNordwr(0x0BE20, 0x17DF), kA650ProtectNordwr(0x0F000, 0x0BFF), kA650ProtectRdonly(0x0FC00, 0x1FFF),
    kA650ProtectNordwr(0x18400, 0x1FFF), kA650ProtectNordwr(0x1A800, 0x1FFF), kA650ProtectNordwr(0x1F400, 0x0443),
    kA650ProtectRdonly(0x1F844, 0x007B), kA650ProtectNordwr(0x1F887, 0x001B), kA650ProtectNordwr(0x1F8C0, 0x0000),
};
static_assert(sizeof(kA650Protect) / sizeof(kA650Protect[0]) == 39, "a650_protect must have 39 entries");
static_assert(sizeof(kAddrModeCntl) / sizeof(kAddrModeCntl[0]) == 12, "a650 has 12 *_ADDR_MODE_CNTL");

#ifdef DAGU_GPU_KERNEL
/* v116：boot-arg 的字符串比较。内核构建里 <cstring> 不一定在 include 路径上，而
 * PE_parse_boot_argn 的字符串形式只会写出裸 token（"cpu"/"cp"/"0"/"1"），逐字
 * 比较就够了。 */
BOOL BootArgIs(const CHAR8 *value, const char *want)
{
    if (!value || !want) return FALSE;
    UINT32 i = 0;
    for (; want[i]; i++) {
        if (value[i] != want[i]) return FALSE;
    }
    return value[i] == '\0';
}
#endif

} // namespace

A650Cp::A650Cp(GpuIo &io, GpuSmmu &smmu, const GpuPlatformData &data)
    : io_(io), smmu_(smmu), data_(data)
{
#ifdef DAGU_GPU_KERNEL
    /* 可重入锁（同一线程的递归允许），默认 sleep（不能拿 spinlock 跨 ApplyHwcg 那种
     * 毫秒级等待，也不能在 DiagnoseTimeout 里读总线）。分配失败不致命：退化成
     * 无锁（只会在并发提交时回到 P1-7 之前的老行为），但要大声报出来。 */
    ring_lock_ = IOLockAlloc();
    if (!ring_lock_) LOG_ERROR(TAG_GPU, GPU_CP, "IOLockAlloc(ring) failed; submit path is unlocked\n");
    /* GAP-22 Phase 2：提交侧的串行化（切 CB0.TTBR0 + 入环 + 推 WPTR）。
     * 与 ring_lock_ 分开是**故意**的：切表必须在"拿 ring 锁之前"完成（它要先等在途
     * 工作退休，而等待期间不能霸占 ring 锁，否则自检/诊断路径会被一起堵住）。 */
    dispatch_lock_ = IOLockAlloc();
    if (!dispatch_lock_) {
        LOG_ERROR(TAG_GPU, GPU_CP, "IOLockAlloc(dispatch) failed; per-VM submit is un-serialized\n");
    }
#endif
}

VOID A650Cp::RingLock()
{
#ifdef DAGU_GPU_KERNEL
    if (ring_lock_) IOLockLock(static_cast<IOLock *>(ring_lock_));
#endif
}

VOID A650Cp::RingUnlock()
{
#ifdef DAGU_GPU_KERNEL
    if (ring_lock_) IOLockUnlock(static_cast<IOLock *>(ring_lock_));
#endif
}

VOID A650Cp::DispatchLock()
{
    /* 0x30 = 等 dispatch 锁的耗时：它把“切表 + 入环 + 推 WPTR 串行化”的开销直接
     * 暴露成一条 trace（正常路径 ~0，跨 VM 时能看见真实排队）。 */
    TRACE_SPAN_BEGIN(tDispatch);
#ifdef DAGU_GPU_KERNEL
    if (dispatch_lock_) IOLockLock(static_cast<IOLock *>(dispatch_lock_));
#endif
    TRACE_SPAN_END(tDispatch, TAG_GPU, GPU_CP, 0x30u, 0ull);
}

VOID A650Cp::DispatchUnlock()
{
#ifdef DAGU_GPU_KERNEL
    if (dispatch_lock_) IOLockUnlock(static_cast<IOLock *>(dispatch_lock_));
#endif
}

A650Cp::~A650Cp()
{
#ifdef DAGU_GPU_KERNEL
    if (ring_lock_) { IOLockFree(static_cast<IOLock *>(ring_lock_)); ring_lock_ = nullptr; }
    if (dispatch_lock_) { IOLockFree(static_cast<IOLock *>(dispatch_lock_)); dispatch_lock_ = nullptr; }
#endif
    FreeBuffer(&sqe_);
    FreeBuffer(&ring_);
    FreeBuffer(&memptrs_);
    FreeBuffer(&scratch_);
}

BOOL A650Cp::AllocBuffer(Buffer *b, BYTES bytes, UINT64 iova)
{
    if (!b || !bytes) return false;
#ifdef DAGU_GPU_KERNEL
    IOPhysicalAddress phys = 0;
    void *raw = IOMallocContiguous(bytes, 0x4000, &phys);
    if (!raw) return false;
    IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)bytes);
    if (!mem) { IOFreeContiguous(raw, (vm_size_t)bytes); return false; }
    /* 与 A650Memory 同一结论：WC 的读回不可靠（dsb 只能挪位）。这里的 SQE 要
     * 写后回读校验、memptrs 更是 CP 写 CPU 读，一律用非缓存。 */
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) { IOFreeContiguous(raw, (vm_size_t)bytes); return false; }

    /* **关键**：`IOMallocContiguous` 分配时用可缓存 physmap 别名清零，脏零行留在
     * cache 里；我们随后用 kIOMapInhibitCache 写同一物理页，脏行一旦被驱逐就会把
     * 0 写回——表现为"写进去的内容莫名变 0"，且失败偏移随物理布局漂移。分配后
     * 立刻按物理地址 clean+invalidate，之后只走非缓存别名。 */
    flush_dcache64((addr64_t)phys, (unsigned)bytes, 1);
    b->raw = raw;
    b->map = map;
    b->cpu = (void *)map->getVirtualAddress();
    b->pa = (UINT64)phys;
#else
    /* host: WC 没有意义，普通内存即可 —— 但**必须 4 KiB 对齐**：这个 pa 会真的写进
     * 页表叶子，而 A650SmmuPageTable::Map 会拒绝非页对齐的 pa。以前的 calloc 因为
     * host 单测一直用 MockSmmu（不看对齐）而没暴露；GAP-22 Phase 2 的切表单测需要
     * 真 A650Smmu，所以这里按页表的要求给对齐内存。 */
    void *cpu = nullptr;
    if (posix_memalign(&cpu, (size_t)0x1000, (size_t)bytes) != 0 || !cpu) return false;
    memset(cpu, 0, (size_t)bytes);
    if (!cpu) return false;
    b->cpu = cpu;
    b->pa = (UINT64)(UINTPTR)cpu;
#endif
    b->bytes = bytes;
    b->iova = iova;
    return true;
}

VOID A650Cp::FreeBuffer(Buffer *b)
{
    if (!b) return;
#ifdef DAGU_GPU_KERNEL
    if (b->map) { ((IOMemoryMap *)b->map)->release(); b->map = nullptr; }
    if (b->raw) { IOFreeContiguous(b->raw, (vm_size_t)b->bytes); b->raw = nullptr; }
#else
    if (b->cpu) free(b->cpu);
#endif
    *b = Buffer{};
}

Result A650Cp::LoadSqe()
{
    if (!data_.sqe_firmware || data_.sqe_firmware_bytes <= 4) {
        LOG_ERROR(TAG_GPU, GPU_CP, "no SQE firmware\n");
        return Result::Unsupported;
    }
    /* The first dword of a650_sqe.fw is a header; the ucode starts at +4
     * (adreno_a6xx.c a6xx_load_fw: fwptr = fw->data + 4). */
    const UINT32 words = (UINT32)((data_.sqe_firmware_bytes - 4) / 4);
    if ((UINT64)words * 4 > kSqeBytes) return Result::Argument;
    auto *dst = static_cast<UINT32 *>(sqe_.cpu);
    const UINT8 *src = data_.sqe_firmware + 4;
    for (UINT32 i = 0; i < words; i++) {
        const UINT8 *p = src + i * 4;
        dst[i] = (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
    }
    /* write-combine 视图的写可能还在 WC 缓冲里：读回前必须 dsb sy 排空，
     * 否则会读到旧内容（和 GMU 载荷那次同一个坑）。 */
#ifdef DAGU_GPU_KERNEL
    __asm__ volatile("dsb sy" ::: "memory");
#endif

    /* Read back through the same (non-cached) view, so this really is memory. */
    for (UINT32 i = 0; i < words; i++) {
        const UINT8 *p = src + i * 4;
        const UINT32 want = (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
        if (dst[i] != want) {
            LOG_ERROR(TAG_GPU, GPU_CP, "sqe verify failed at %u: got=0x%x want=0x%x\n",
                      i, dst[i], want);
            return Result::MemoryFailed;
        }
    }
    LOG_DEBUG(TAG_GPU, GPU_CP, "sqe loaded: %u words (%u bytes)\n", words, words * 4);
    return Result::Ok;
}

Result A650Cp::HwInit()
{
    /* 顺序完全照 J716fA650Cp.c:370-450 的 a650_hw_init（真机跑过的 A650 v2 序列），
     * 它的每一段都能在 Linux drivers/gpu/drm/msm/adreno/a6xx_gpu.c a6xx_hw_init 里找到
     * 对应语句。分段的理由写在每段开头：它们互相有依赖，不能换位置。 */

    /* --- 1. 放开 GBIF halt：我先关掉 GX 的 halt，让后续 GX 域寄存器可写。 --- */
    io_.Write(Window::Gpu, kGpuGbifHalt * 4, 0);
    io_.Write(Window::Gpu, kRbbmGbifHalt * 4, 0);
    /* 回读确认（参考实现写完立即读 GBIF_HALT）：halt 没放开时后面的写会**静默丢弃**。 */
    const UINT32 gbif_halt = io_.Read(Window::Gpu, kGpuGbifHalt * 4);

    /* --- 2. 关掉 TrustZone 内存窗口（secure rendering 不用，不关会白占一段 VA）。
     * a6xx_gpu.c:330-339 先写 CNTL=0，再写 64 位 TRUSTED_BASE=0，再写 SIZE=0。 --- */
    io_.Write(Window::Gpu, kRbbmSecvidTsbCntl * 4, 0);
    io_.Write(Window::Gpu, kRbbmSecvidTsbTrustedBase * 4, 0);
    io_.Write(Window::Gpu, (kRbbmSecvidTsbTrustedBase + 1) * 4, 0);   /* HI 半 */
    io_.Write(Window::Gpu, kRbbmSecvidTsbTrustedSize * 4, 0);

    /* --- 3. 12 个块的地址模式使能。参考实现在 hwcg 之前，此处同样。 --- */
    for (UINT32 i = 0; i < 12; i++) io_.Write(Window::Gpu, kAddrModeCntl[i] * 4, 1u);

    /* --- 4. 硬件时钟门控（GAP-04）：SP 时钟先关再用表开，必须在 CP/SQE 启动前。 --- */
    if (A650HwcgApply(io_) != Result::Ok) return Result::Fault;

    /* --- 5. GBIF QSB 四轴 + 全局 QoS + 性能计数器“GPU 忙”归集。 --- */
    for (UINT32 r = kGbifQsbSide0; r <= kGbifQsbSide3; r++)
        io_.Write(Window::Gpu, r * 4, kGbifQsbSideValue);
    io_.Write(Window::Gpu, kRbbmGbifClientQosCntl * 4, kRbbmGbifQosValue);
    io_.Write(Window::Gpu, kRbbmPerfctrGpuBusyMasked * 4, 0xffffffffu);

    /* --- 6. UCHE（L2）：写范围/陷阱/直写基址 = 整段 VA，关掉 L2 bypass。
     * **不写 UCHE_GMEM_RANGE_MIN/MAX(0x0E0B/0x0E0D)**：A650 是 0-based GMEM
     * （ADRENO_6XX_GEN3，MSM_PARAM_GMEM_BASE = 0），Linux a6xx_hw_init 在 a650_family
     * 上显式跳过这两条；照抄 0x00100000 起始会把 GMEM 窗口推到错误的位置。 --- */
    io_.Write(Window::Gpu, kUcheWriteRangeMax * 4, (UINT32)kUcheWriteRangeMaxV);
    io_.Write(Window::Gpu, (kUcheWriteRangeMax + 1) * 4, (UINT32)(kUcheWriteRangeMaxV >> 32));
    io_.Write(Window::Gpu, kUcheTrapBase * 4, (UINT32)kUcheTrapBaseV);
    io_.Write(Window::Gpu, (kUcheTrapBase + 1) * 4, (UINT32)(kUcheTrapBaseV >> 32));
    io_.Write(Window::Gpu, kUcheWriteThruBase * 4, (UINT32)kUcheWriteThruBaseV);
    io_.Write(Window::Gpu, (kUcheWriteThruBase + 1) * 4, (UINT32)(kUcheWriteThruBaseV >> 32));
    io_.Write(Window::Gpu, kUcheFilterCntl * 4, kUcheFilterCntlV);
    io_.Write(Window::Gpu, kUcheCacheWays * 4, kUcheCacheWaysV);
    io_.Write(Window::Gpu, kUcheModeCntl * 4, kUcheModeCntlV);
    io_.Write(Window::Gpu, kUcheClientPf * 4, kUcheClientPfV);

    /* --- 7. CP：取指队列门限、mem pool、AHB、性能计数选择。 --- */
    io_.Write(Window::Gpu, kCpMemPoolSize * 4, kCpMemPoolWords);
    io_.Write(Window::Gpu, kCpRoqThresholds2 * 4, 0x02000140u);
    io_.Write(Window::Gpu, kCpRoqThresholds1 * 4, 0x8040362Cu);
    io_.Write(Window::Gpu, kCpAhbCntl * 4, 1u);
    io_.Write(Window::Gpu, kCpPerfctrCpSel0 * 4, 0u);   /* a650 的 CP 不挂性能计数器 */

    /* --- 8. 前端：PC 调试 ECO、全局性能计数器开关。 --- */
    io_.Write(Window::Gpu, kPcDbgEcoCntl * 4, kPcDbgEcoCntlV);
    io_.Write(Window::Gpu, kRbbmPerfctrCntl * 4, 1u);

    /* --- 9. UBWC（HBB=16）：RB / TPL1 / SP 三件套 + TPL1 双三次采样权重表。
     * 缺 NC_MODE_CNTL 时 UBWC 压缩纹理按线性读 → 花屏；三项必须同批下发。 --- */
    io_.Write(Window::Gpu, kRbNcModeCntl * 4, kRbNcModeCntlV);
    io_.Write(Window::Gpu, kTpl1NcModeCntl * 4, kTpl1NcModeCntlV);
    io_.Write(Window::Gpu, kSpNcModeCntl * 4, kSpNcModeCntlV);
    for (UINT32 i = 0; i < 5; i++)
        io_.Write(Window::Gpu, (kTpl1BicubicWeights0 + i) * 4, kBicubicWeights[i]);

    /* --- 10. GMU 侧：CX busy 掩码 + 电源计数器（选 bit5 那一路，使能）。
     * 偏移基准：Window::Gmu 的 dword 序号 = 绝对号 - gmu2gpu_offset(0x1A800)，
     * 与 A650Hwcg.h 的 kSptpracClockControl = 0x080 同一坐标系；参考实现的字节偏移
     * = dword * 4（J716fA650Cp.c:53-56）。三个偏移都在 0x30000 窗口内。 --- */
    io_.Write(Window::Gmu, kGmuAoGmuCxBusyMask * 4, kGmuCxBusyMaskV);
    UINT32 pwr_sel = io_.Read(Window::Gmu, kGmuPwrCntSel0 * 4);
    io_.Write(Window::Gmu, kGmuPwrCntSel0 * 4, (pwr_sel & ~0xffu) | kGmuPwrCntSel5);
    io_.Write(Window::Gmu, kGmuPwrCntEnable * 4, 1u);

    /* --- 11. CP_PROTECT 表：**必须在 CP_ME_INIT 之前**。默认全 0 的保护项覆盖 [0,0]
     * 是良性的；但一旦 APIV 生效而表没装，CP 自己的寄存器写会报 protect fault。 --- */
    io_.Write(Window::Gpu, kCpProtectCntl * 4, kCpProtectCntlV);
    for (UINT32 i = 0; i < 38; i++)
        io_.Write(Window::Gpu, (kCpProtectBase + i) * 4, kA650Protect[i]);
    io_.Write(Window::Gpu, (kCpProtectBase + 47) * 4, kA650Protect[38]);

    /* --- 12. APRIV：ring / SQE 取指 / rptr shadow 走特权路径（a650 features bit21）。 --- */
    io_.Write(Window::Gpu, kCpAprivCntl * 4, kCpAprivA650);

    /* --- 13. 中断掩码 + 挂死检测门限。门限必须与 mask 里的 bit23 配套，
     * 只开位不配门限 = 该位永不触发（见 kHangDetectCycles 注释）。 --- */
    io_.Write(Window::Gpu, kRbbmInt0Mask * 4, kRbbmIntMaskA650);
    io_.Write(Window::Gpu, kRbbmInterfaceHangIntCntl * 4, (1u << 30) | kHangDetectCycles);
    io_.Barrier();

    /* hwcg 的读回/核对/恢复由 A650HwcgApply 自己完成；这里不能再写 RBBM_CLOCK_CNTL。 */
    LOG_DEBUG(TAG_GPU, GPU_CP, "hw_init done: gbif_halt=0x%x int_mask=0x%x apriv=0x%x\n",
              gbif_halt, kRbbmIntMaskA650, kCpAprivA650);
    /* 回读校验（写后读是唯一能证明"寄存器真的落了"的证据；此时 GX 已开，读安全）。
     * 挑的是“错位/被覆盖”最容易暴露的几项：int_mask、hang 门限、UBWC(SP)、
     * CP_PROTECT 第 39 项、UCHE 地址上限。 */
    LOG_DEBUG(TAG_GPU, GPU_CP, "hw_init readback: int_mask=0x%x hang_int_cntl=0x%x sp_nc=0x%x "
                               "protect_cntl=0x%x protect[47]=0x%x uche_wrmax=0x%llx\n",
              (UINT32)io_.Read(Window::Gpu, kRbbmInt0Mask * 4),
              (UINT32)io_.Read(Window::Gpu, kRbbmInterfaceHangIntCntl * 4),
              (UINT32)io_.Read(Window::Gpu, kSpNcModeCntl * 4),
              (UINT32)io_.Read(Window::Gpu, kCpProtectCntl * 4),
              (UINT32)io_.Read(Window::Gpu, (kCpProtectBase + 47) * 4),
              (unsigned long long)(((UINT64)io_.Read(Window::Gpu, (kUcheWriteRangeMax + 1) * 4) << 32) |
                                   io_.Read(Window::Gpu, kUcheWriteRangeMax * 4)));
    return Result::Ok;
}

Result A650Cp::RingProgram()
{
    const UINT32 memptrs_lo = (UINT32)kMemptrsIova;
    io_.Write(Window::Gpu, kCpRbBase * 4, (UINT32)kRingIova);
    io_.Write(Window::Gpu, kCpRbBaseHi * 4, (UINT32)(kRingIova >> 32));
    io_.Write(Window::Gpu, kCpRbCntl * 4, kCpRbCntlA650);
    io_.Write(Window::Gpu, kCpRbRptrAddr * 4, memptrs_lo);
    io_.Write(Window::Gpu, kCpRbRptrAddrHi * 4, 0);
    io_.Write(Window::Gpu, kCpRbWptr * 4, 0);
    io_.Barrier();
    wptr_ = 0;
    /* memptrs 布局（msm_ringbuffer.h:26-29 / NativeAdrenoRing.cpp）：
     *   +0 = rptr shadow（**CP 写**）、+4 = fence、+8 = bv_rptr、+12 = bv_fence。
     * 这里**没有 wptr**：wptr 只走 CP_RB_WPTR 寄存器（单位 dwords）。
     * 以前把 wptr 写进 [0] 会覆盖 CP 的 rptr shadow（并把它设成 9="环空"）。 */
    auto *mp = static_cast<volatile UINT32 *>(memptrs_.cpu);
    mp[0] = 0;
    mp[1] = 0;
    mp[2] = 0;
    mp[3] = 0;
    LOG_DEBUG(TAG_GPU, GPU_CP, "ring programmed: base=0x%llx cntl=0x%x rptr_addr=0x%x\n",
              (unsigned long long)kRingIova, kCpRbCntlA650, memptrs_lo);
    return Result::Ok;
}

Result A650Cp::SubmitMeInit()
{
    /* a6xx_cp_init: CP_ME_INIT with 8 payload words — mask, three hardware
     * contexts, no header dump, then zeros (no workarounds, no power-up list). */
    UINT32 packet[1 + kMeInitPayload] = {0};
    packet[0] = Pm4Type7(kMeInitOpcode, kMeInitPayload);
    packet[1] = kMeInitMask;
    packet[2] = 0x00000003u;   /* hardware contexts */
    packet[3] = 0x20000000u;   /* error detection, no header dump */

    const UINT32 dwords = 1 + kMeInitPayload;
    /* 入环 + kick 走同一把 ring 锁（此时 ready_ 尚为 false，SubmitGate 不适用）。
     * 注意：me_init 是**第一条** CP 包，想要它按顺序执行就必须等它被消费，
     * 所以这里既不能走 RingKick（带 fence 重试）也不能只写 WPTR 不等。 */
    /* GAP-22 Phase 2：初始化阶段 active_vm_ 一定是 kKernelVm，这里的
     * EnsureVmLocked 走快路径（零 MMIO）；写它是为了守住不变量：任何一次
     * "把包塞进环"都必须在 dispatch_lock 下、且 CB0 已指向该包的地址空间。 */
    DispatchLock();
    Result r = EnsureVmLocked(kKernelVm);
    if (r != Result::Ok) {
        DispatchUnlock();
        return r;
    }
    RingLock();
    UINT32 end_wptr = 0;
    r = RingEnqueue(packet, dwords, &end_wptr);
    if (r == Result::Ok) {
        /* 只有写 CP_RB_WPTR 寄存器；memptrs 里没有 wptr 字段。 */
        io_.Barrier();
        io_.Write(Window::Gpu, kCpRbWptr * 4, end_wptr);
        io_.Barrier();
    }
    RingUnlock();
    DispatchUnlock();
    if (r != Result::Ok) return r;
    LOG_DEBUG(TAG_GPU, GPU_CP, "me_init submitted: %u dwords, wptr=%u\n", dwords, end_wptr);

    /* 存活判据：CP 必须把 ring 消费掉。读指针有两个可能去向——
     * 寄存器 CP_RB_RPTR，以及 memptrs[1]（APRIV/NO_UPDATE 会影响回写路径），
     * 两个都读，任一追平 wptr 即认为 CP 在跑。 */
    volatile UINT32 *mp2 = static_cast<volatile UINT32 *>(memptrs_.cpu);
    UINT32 rptr_mem = 0;
    for (UINT32 i = 0; i < kPollCount; i++) {
        rptr_ = io_.Read(Window::Gpu, kCpRbRptr * 4);
        rptr_mem = mp2[0];            /* +0 是 CP 写的 rptr shadow，不是 wptr */
        if (rptr_ == wptr_ || rptr_mem == wptr_) {
            consumed_ = true;
            LOG_DEBUG(TAG_GPU, GPU_CP, "cp consumed the ring: rptr_reg=%u rptr_mem=%u wptr=%u (polls=%u)\n",
                      rptr_, rptr_mem, wptr_, i + 1);
            return Result::Ok;
        }
        io_.DelayUs(kPollDelayUs);
    }
    LOG_ERROR(TAG_GPU, GPU_CP,
              "cp did not consume the ring: wptr=%u rptr_reg=%u rptr_mem=%u memptrs[0..3]=%u/%u/%u/%u\n",
              wptr_, rptr_, rptr_mem, (UINT32)mp2[0], (UINT32)mp2[1], (UINT32)mp2[2], (UINT32)mp2[3]);

    /* 三种可能，靠下面的回读区分：
     *   A SQE 微码取指失败  → SMMU CB0 FSR 非零、FAR ≈ 0x2000000（SQE IOVA）
     *   B 寄存器没落         → 回读与写入不一致
     *   C CP 起来了但没看环  → 回读全对且 SMMU 干净，那就是启动顺序/使能位问题 */
    LOG_ERROR(TAG_GPU, GPU_CP, "diag: sqe_base=0x%llx sqe_cntl=%u rb_base=0x%llx rb_cntl=0x%x wptr=%u\n",
              (unsigned long long)(((UINT64)io_.Read(Window::Gpu, kCpSqeInstrBaseHi * 4) << 32) |
                                   io_.Read(Window::Gpu, kCpSqeInstrBase * 4)),
              (UINT32)io_.Read(Window::Gpu, kCpSqeCntl * 4),
              (unsigned long long)(((UINT64)io_.Read(Window::Gpu, kCpRbBaseHi * 4) << 32) |
                                   io_.Read(Window::Gpu, kCpRbBase * 4)),
              (UINT32)io_.Read(Window::Gpu, kCpRbCntl * 4),
              (UINT32)io_.Read(Window::Gpu, kCpRbWptr * 4));
    LOG_ERROR(TAG_GPU, GPU_CP, "diag: cp_int_status(0x823)=0x%x cp_hw_fault(0x821)=0x%x rbbm_status(0x210)=0x%x\n",
              (UINT32)io_.Read(Window::Gpu, 0x823 * 4),
              (UINT32)io_.Read(Window::Gpu, 0x821 * 4),
              (UINT32)io_.Read(Window::Gpu, 0x210 * 4));
    /* GAP-22 Phase 1：偏移全部走 A650SmmuRegs.h（CP 的 SQE/ring/memptrs/scratch
     * 映射在 CB0 = kernel_vm_，所以主判据仍是 CB0；CB1 的 FSR 附带打出来，
     * 因为 GMU 侧流已经拆到 CB1，故障可能是它引起的）。 */
    const UINT32 cb0 = SmmuCbOffset(kSmmuCbGpu);
    const UINT32 cbfsr = io_.Read(Window::Smmu, cb0 + kCbFsr);
    const UINT32 cbfar_lo = io_.Read(Window::Smmu, cb0 + kCbFarLo);
    const UINT32 cbfar_hi = io_.Read(Window::Smmu, cb0 + kCbFarHi);
    const UINT32 fsynr0 = io_.Read(Window::Smmu, cb0 + kCbFsynr0);
    const UINT32 cb1fsr = io_.Read(Window::Smmu, SmmuCbOffset(kSmmuCbGmu) + kCbFsr);
    const UINT32 gfsr = io_.Read(Window::Smmu, kSmmuGfsr);
    const UINT64 fault_va = ((UINT64)cbfar_hi << 32) | cbfar_lo;
    /* CBn_FSR 是位标志（TF=1/AFF=2/PF=3/EF=4/TLBMCF=5/TLBLKF=6/ASF=7/UUT=8/MULTI=31），
     * 不是 ARMv8 DFSR 的 FS 码。FSYNR0：IND=bit6(取指)、PNU=bit5(1=特权)、WNR=bit4(写)。 */
    LOG_ERROR(TAG_GPU, GPU_CP,
              "diag: smmu gfsr=0x%x cb0_fsr=0x%x(TF=%u AFF=%u PF=%u EF=%u MULTI=%u) far=0x%llx "
              "fsynr0=0x%x(IND=%u PNU=%u WNR=%u) cb1_fsr=0x%x\n",
              gfsr, cbfsr,
              (UINT32)((cbfsr >> 1) & 1u), (UINT32)((cbfsr >> 2) & 1u),
              (UINT32)((cbfsr >> 3) & 1u), (UINT32)((cbfsr >> 4) & 1u),
              (UINT32)((cbfsr >> 31) & 1u),
              (unsigned long long)fault_va, fsynr0,
              (UINT32)((fsynr0 >> 6) & 1u), (UINT32)((fsynr0 >> 5) & 1u),
              (UINT32)((fsynr0 >> 4) & 1u), cb1fsr);
    io_.Write(Window::Smmu, cb0 + kCbFsr, 0xffffffffu);   /* FSR 是 W1C，读完清掉 */
    io_.Barrier();

    /* 对质：把出故障地址在**我们页表里的叶子描述符**读回来。
     * 若这里 AF(bit10) 是 1 而硬件报 AF fault，说明硬件读到的不是这份内存。 */
    UINT64 leaf = 0;
    if (smmu_.Describe(fault_va, &leaf) == Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_CP, "diag: ours pte=0x%llx valid=%u af=%u ap=%u attr=%u sh=%u\n",
                  (unsigned long long)leaf, (UINT32)(leaf & 3ull),
                  (UINT32)((leaf >> 10) & 1u), (UINT32)((leaf >> 6) & 3u),
                  (UINT32)((leaf >> 2) & 7u), (UINT32)((leaf >> 8) & 3u));
    } else {
        LOG_ERROR(TAG_GPU, GPU_CP, "diag: Describe(0x%llx) unsupported\n",
                  (unsigned long long)fault_va);
    }
    return Result::Timeout;
}

/* ---- GAP-22 Phase 2：每进程地址空间的切表 ---------------------------------- */

/* 把 CP 锁存成 poisoned_。**必须**在 dispatch_lock 外或内层锁内调用（这里只拿
 * ring_lock_，锁序 dispatch → ring 合法）。dz 用它的场景都只有一个：切表/排空
 * 出现了不能恢复的错误，之后任何提交都不能再发出去。 */
Result A650Cp::EnsureVmLocked(UINT32 vm)
{
    /* kGmuVm 是 CB1 的地址空间，不能作为 CB0 的切表目标；未知的高位 VM 也不能
     * （smmu_.ActivateVm 会拒，但这里先退一个明确的 Argument）。 */
    if (vm != kKernelVm && vm < kFirstProcVm) return Result::Argument;

    /* ---- v116：Cp 模式（CP_SMMU_TABLE_UPDATE 环内切表）---------------------
     * 判据是 **ring_vm_**（环里已排队的最新目标 VM）而不是 active_vm_（CPU 上次写
     * 进 CB0.TTBR0 的 VM）：环里可能已经排着"切到 X"的前导、CP 还没执行到它，此时
     * 再排一笔到 X 的提交就是快路径（零前导、零 MMIO、零 drain）。
     * 关键差别：这里**不**等 fence、**不**写 CB0.TTBR0 —— 表由 CP 在环内切，所以
     * 跨进程提交不再有 5–8 ms 的 VmDrain 同步排空停顿。 */
    if (ttbr_mode_ == TtbrSwitchMode::Cp) {
        if (ring_vm_ == vm) return Result::Ok;
        const UINT64 ttbr0 = smmu_.VmTtbr0(vm);
        if (!ttbr0) {
            /* 拿不到可编程的 TTBR0（VM 不存在 / 单 CB 回退）。**不要**在这里悄悄
             * fallback 到 CPU 切表：模式是启动自检定下的，运行中换语义会让两种切表
             * 记账互相矛盾，而且失败会让包在错误的地址空间里执行。 */
            LOG_ERROR(TAG_GPU, GPU_CP,
                      "cp table switch refused: vm=%u has no TTBR0 (unknown vm or single CB)\n",
                      vm);
            return Result::Argument;
        }
        pending_ttbr0_ = ttbr0;
        pending_vm_ = vm;
        cp_switch_pending_ = true;
        LOG_DEBUG(TAG_GPU, GPU_CP,
                  "cp table switch queued: %u -> %u ttbr0=0x%llx\n",
                  ring_vm_, vm, (unsigned long long)ttbr0);
        return Result::Ok;
    }

    /* Cpu 模式（默认）：快路径 = CB0 已经在该地址空间上 —— 零等待、零 MMIO、零 TLBI。
     * 这是真机最热的一条路（同一进程连发几十笔），跨进程才走下面的慢路径。 */
    if (active_vm_ == vm) return Result::Ok;

    const UINT32 from_vm = active_vm_;
    const UINT64 t0 = NowNs();
    /* 0x31 = 慢路径（一次真实切表）耗时，arg0 = (from_vm << 16) | vm。 */
    TRACE_SPAN_BEGIN(tSwitch);
    /* 慢路径第 1 步：等**全部**在途工作退休。
     * 为什么是"全部"而不是"最后一笔"：CB0.TTBR0 一换，之后所有翻译都走新表；而
     * CP 可能还在执行上一笔提交里的 IB/ring 包（它们引用的是旧地址空间）。
     * 只有 retired >= issued 才能保证"环里没有任何指向旧表的活跃工作"。
     * WaitFenceTimeout 用的是 memptrs.fence（CP 写、CPU 只读），不读 GPU 寄存器，
     * 所以 CP 挂死时这里也不会把 CPU 一起挂住。 */
    const UINT32 issued = __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
    if (issued && memptrs_.cpu) {
        const UINT32 retired = static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
        if (retired < issued) {
            const Result drained = WaitFenceTimeout(issued, 2000000000ull);
            if (drained != Result::Ok) {
                RingLock();
                __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
                RingUnlock();
                LOG_ERROR(TAG_GPU, GPU_CP,
                          "vm switch refused: drain timed out (issued=%u retired=%u vm=%u %s) "
                          "-> CB0.TTBR0 left untouched, CP poisoned\n",
                          issued, retired, vm, ResultName(drained));
                return drained;
            }
        }
    }

    /* 慢路径第 2 步：切 CB0.TTBR0（smmu 内部回读比对；**不做 TLBIALL**）。 */
    const Result switched = smmu_.ActivateVm(vm);
    if (switched != Result::Ok) {
        RingLock();
        __atomic_store_n(&poisoned_, true, __ATOMIC_RELEASE);
        RingUnlock();
        LOG_ERROR(TAG_GPU, GPU_CP,
                  "vm switch failed: vm=%u (%s) -> CB0.TTBR0 write/readback broken, CP poisoned\n",
                  vm, ResultName(switched));
        return Result::SmmuFailed;
    }
    active_vm_ = vm;
    /* 切表栅栏（P0）：CB0.TTBR0 已经换掉，CP 的 PFP 预取可能还停在旧地址空间。
     * 下一笔入环的首包必须带 CP_WAIT_FOR_IDLE + CP_WAIT_FOR_ME。 */
    vm_just_switched_ = true;
    ++switch_count_;
    (void)__atomic_add_fetch(&cpu_table_switches_, 1ull, __ATOMIC_RELAXED);
    const UINT64 dt_ns = NowNs() - t0;
    const UINT64 dt_us = dt_ns / 1000ull;
    drain_us_total_ += dt_us;
    if (dt_us > drain_us_max_) drain_us_max_ = dt_us;
    LOG_DEBUG(TAG_GPU, GPU_CP,
              "vm switch: %u -> %u in %llu us (switches=%llu)\n",
              from_vm, vm, (unsigned long long)dt_us, (unsigned long long)switch_count_);
    TRACE_SPAN_END(tSwitch, TAG_GPU, GPU_CP, 0x31u,
                   ((UINT64)from_vm << 16) | (UINT64)vm);
    return Result::Ok;
}

/* 关连接时把 CB0 从该 VM 上切走。调用点（A650UserClient 的销毁链）保证：
 * 此时该连接的 BO 已经全部解映射、且 waitPendingWork 已经等过它的 lastFence_。
 * 这里再兜一次底：只要还有未退休的 issued 就等 2 s；**无论等没等到**都尝试把
 * TTBR0 切回 kernel_vm_ —— 绝不能让它指着即将被 DestroyVm 释放的根表
 * （那会让下一次任何提交在已释放的物理页上走表）。 */
VOID A650Cp::QuiesceAndDetachVm(UINT32 vm)
{
    DispatchLock();
    /* 只要**任何一个**软件视角认为硬件还可能停在该 VM 上，就必须切走：
     *   ring_vm_        — Cp 模式：环里最后一笔 CP_SMMU_TABLE_UPDATE 的目标；
     *   active_vm_      — Cpu 模式：CPU 上次写进 CB0.TTBR0 的 VM；
     *   smmu_.ActiveVm()— SMMU 自己记的活跃 VM（NoteActiveVm / ActivateVm 都会更新）。
     * 三处取并集是**故意**冗余：任何一处漏判，DestroyVm 就会在硬件还指着该 VM 根表时
     * 把表还给池（跨进程串显存 / panic）。 */
    if (ring_vm_ == vm || active_vm_ == vm || smmu_.ActiveVm() == vm) {
        if (!__atomic_load_n(&poisoned_, __ATOMIC_ACQUIRE) && memptrs_.cpu) {
            const UINT32 issued = __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
            if (issued) {
                const UINT32 retired =
                    static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
                /* 还有未退休的提交：先等（最多 2 s）。等不到也照样切 —— 让 TTBR0
                 * 继续指着一个马上要被释放的根表是更坏的结果。 */
                if (retired < issued) {
                    (void)WaitFenceTimeout(issued, 2000000000ull);
                }
            }
        }
        /* 环里所有引用该 VM 的包（Cp 模式的 CP_SMMU_TABLE_UPDATE + IB）此刻都已经
         * 执行完毕，所以**只能**用 CPU MMIO 回切内核表：再往环里送一个切表包毫无
         * 意义（正要 stop 这条连接），而且 CPU 写是唯一与"硬件此刻空闲"同步的手段。 */
        const Result back = smmu_.ActivateVm(kKernelVm);
        smmu_.NoteActiveVm(kKernelVm);
        active_vm_ = kKernelVm;
        ring_vm_ = kKernelVm;
        pending_ttbr0_ = 0;
        pending_vm_ = kKernelVm;
        cp_switch_pending_ = false;
        /* 回切内核表也是一次切表：下一笔入环首包同样需要栅栏。 */
        vm_just_switched_ = true;
        if (back == Result::Ok) {
            ++switch_count_;
            (void)__atomic_add_fetch(&cpu_table_switches_, 1ull, __ATOMIC_RELAXED);
            LOG_DEBUG(TAG_GPU, GPU_CP, "vm detach: %u -> kernel (switches=%llu)\n",
                      vm, (unsigned long long)switch_count_);
        } else {
            LOG_ERROR(TAG_GPU, GPU_CP,
                      "vm detach failed: %u -> kernel (%s); CB0.TTBR0 may still point at a "
                      "released root table\n", vm, ResultName(back));
        }
    }
    DispatchUnlock();
}

VOID A650Cp::VmSwitchStats(UINT64 *switches, UINT64 *drain_us_total, UINT64 *drain_us_max) const
{
    if (switches) *switches = switch_count_;
    if (drain_us_total) *drain_us_total = drain_us_total_;
    if (drain_us_max) *drain_us_max = drain_us_max_;
}

/* ---- v116（Phase 2）：CP_SMMU_TABLE_UPDATE(0x53) 硬件环内切表 ---------------- */

VOID A650Cp::SetTtbrSwitchMode(TtbrSwitchMode mode)
{
    /* 只在启动自检阶段定模式（发布边界之前、没有任何用户连接）。之后线程只读，
     * 所以这里不需要原子写；真正并发的是两个统计计数器（见 CpTableSwitchStats）。 */
    if (ttbr_mode_ == mode) return;
    ttbr_mode_ = mode;
    LOG_INFO(TAG_GPU, GPU_CP, "ttbr switch mode: %s\n",
             mode == TtbrSwitchMode::Cp ? "cp (CP_SMMU_TABLE_UPDATE in ring)" : "cpu (drain + CPU MMIO)");
}

A650Cp::TtbrSwitchMode A650Cp::GetTtbrSwitchMode() const
{
    return ttbr_mode_;
}

VOID A650Cp::CpTableSwitchStats(UINT64 *cp_switches, UINT64 *cpu_switches) const
{
    if (cp_switches) {
        *cp_switches = __atomic_load_n(const_cast<UINT64 *>(&cp_table_switches_), __ATOMIC_RELAXED);
    }
    if (cpu_switches) {
        *cpu_switches = __atomic_load_n(const_cast<UINT64 *>(&cpu_table_switches_), __ATOMIC_RELAXED);
    }
}

/* 9 词前导精确形状（dword 0..8）：
 *   [0] CP_WAIT_FOR_IDLE(0x26, count=0)
 *   [1] CP_WAIT_FOR_ME(0x13, count=0)
 *   [2] CP_SMMU_TABLE_UPDATE(0x53, count=4)      ← 头字由 Pm4Type7 生成（含两段奇偶校验）
 *   [3] lower_32_bits(ttbr0)
 *   [4] upper_32_bits(ttbr0)                      ← [63:48] 是 ASID（SM8250 TCR.A1=0）
 *   [5] contextidr = 0                            ← 与 kgsl / Adreno740 实现一致（ASID 在 TTBR0）
 *   [6] cb_num     = 0                            ← GPU 用 CB0
 *   [7] CP_WAIT_FOR_ME(0x13, count=0)
 *   [8] CP_WAIT_FOR_IDLE(0x26, count=0)
 * 依据：refs/.../adreno_iommu.c:254-303 _adreno_iommu_set_pt_v2_a6xx
 * （_adreno_iommu_add_idle_cmds + cp_wait_for_me + cp_packet(CP_SMMU_TABLE_UPDATE,4)
 *  [lo, hi, contextidr, cb_num] + cp_wait_for_me + _adreno_iommu_add_idle_cmds），
 * 以及 UniXNU/drivers/Adreno740/NativeAdrenoRing.cpp:225-227 的同一编码
 * （update = {ttbr0 lo, ttbr0 hi, 0, 0}）。头字一律走 A650Pm4.h 的 Pm4Type7，
 * 绝不手写，保证与其余包的奇偶校验位完全同源。 */
UINT32 A650Cp::BuildCpTableUpdate(UINT32 *pkt, UINT64 ttbr0) const
{
    UINT32 n = 0;
    pkt[n++] = Pm4Type7(0x26u, 0);      /* CP_WAIT_FOR_IDLE */
    pkt[n++] = Pm4Type7(0x13u, 0);      /* CP_WAIT_FOR_ME   */
    pkt[n++] = Pm4Type7(0x53u, 4);      /* CP_SMMU_TABLE_UPDATE：ttbr0 lo/hi + contextidr + cb_num */
    pkt[n++] = (UINT32)(ttbr0 & 0xffffffffull);
    pkt[n++] = (UINT32)(ttbr0 >> 32);   /* 高 32 位里含 [63:48] 的 ASID */
    pkt[n++] = 0u;                      /* contextidr */
    pkt[n++] = 0u;                      /* cb_num（CB0） */
    pkt[n++] = Pm4Type7(0x13u, 0);      /* CP_WAIT_FOR_ME   */
    pkt[n++] = Pm4Type7(0x26u, 0);      /* CP_WAIT_FOR_IDLE */
    return n;
}

VOID A650Cp::CommitCpTableUpdateLocked()
{
    if (!cp_switch_pending_) return;
    const UINT32 vm = pending_vm_;
    const UINT64 ttbr0 = pending_ttbr0_;
    ring_vm_ = vm;
    cp_switch_pending_ = false;
    pending_ttbr0_ = 0;
    pending_vm_ = kKernelVm;
    /* 9 词前导自带首尾 WAIT_FOR_IDLE/ME，所以这里**不再**需要 Cpu 模式的 2 词栅栏。 */
    vm_just_switched_ = false;
    ++switch_count_;
    (void)__atomic_add_fetch(&cp_table_switches_, 1ull, __ATOMIC_RELAXED);
    /* 软件侧"当前活跃 VM"跟着 CP 走：只更新记录，**不写 MMIO**。 */
    smmu_.NoteActiveVm(vm);
    /* 事件号 0x36 = GPU_CP.CpTableSwitch（TraceEvents.def:62）。Cpu 模式那次
     * "切表前排空"才属于 0x31 VmDrain；Cp 模式没有排空，arg0 记本次由 CP 写进
     * CB0.TTBR0 的 64 位值。 */
    TRACE_MARK(TAG_GPU, GPU_CP, 0x36u, ttbr0);
    LOG_DEBUG(TAG_GPU, GPU_CP,
              "cp table switch: -> vm=%u ttbr0=0x%llx (cp_switches=%llu)\n",
              vm, (unsigned long long)ttbr0,
              (unsigned long long)__atomic_load_n(&cp_table_switches_, __ATOMIC_RELAXED));
}

Result A650Cp::FlushPendingCpTableUpdateLocked()
{
    if (!cp_switch_pending_) return Result::Ok;
    UINT32 pkt[9] = {0};
    const UINT32 dwords = BuildCpTableUpdate(pkt, pending_ttbr0_);
    const Result r = SubmitGate(pkt, dwords);
    if (r == Result::Ok) {
        CommitCpTableUpdateLocked();
    } else {
        /* 没进环 / CP 没消费：硬件没有任何变化，撤销 pending 即可（下一笔重发）。 */
        cp_switch_pending_ = false;
        pending_ttbr0_ = 0;
        pending_vm_ = kKernelVm;
    }
    return r;
}

/* ---------------------------------------------------------------------------
 * v116 实证探针：只跑一次（启动自检），失败不污染引擎。
 * 为什么必须"回读硬件"而不是"信任我们写进去了"：CP_SMMU_TABLE_UPDATE 是 SQE 解码
 * 的包，CP 完全可能因为固件版本 / 权限 / 包形状而静默丢弃它（rptr 照常前进、没有
 * fault）。只有 CB0.TTBR0 的实时回读能证明表真的换了 —— 否则我们会把一个永远不切表
 * 的 Cp 模式带到用户态，比 5–8 ms 的 drain 糟糕得多。
 * ------------------------------------------------------------------------ */
BOOL A650Cp::ProbeCpTableSwitch(UINT32 test_vm)
{
    if (!ready_) return false;
    const UINT64 target = smmu_.VmTtbr0(test_vm);
    const UINT64 kern = smmu_.VmTtbr0(kKernelVm);
    if (!target || !kern || target == kern) {
        LOG_WARN(TAG_GPU, GPU_CP,
                 "cp: CP_SMMU_TABLE_UPDATE probe skipped (vm=%u ttbr0=0x%llx kern=0x%llx%s)\n",
                 test_vm, (unsigned long long)target, (unsigned long long)kern,
                 (target && kern) ? " (identical encodings)" : " (no TTBR0 encoding)");
        return false;
    }

    DispatchLock();
    /* ① 先让流水线空下来：在途 IB 必须在切表之前执行完，否则它们会在**新表**下被
     *    解释（探针只跑一次，慢一点无所谓，正确性优先）。 */
    const UINT32 issued = __atomic_load_n(&issued_seq_, __ATOMIC_ACQUIRE);
    if (issued && memptrs_.cpu) {
        const UINT32 retired =
            static_cast<const volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4];
        if (retired < issued) {
            const Result drained = WaitFenceTimeout(issued, 2000000000ull);
            if (drained != Result::Ok) {
                DispatchUnlock();
                LOG_WARN(TAG_GPU, GPU_CP,
                         "cp: CP_SMMU_TABLE_UPDATE probe FAILED (pipeline did not drain: %s), "
                         "fallback to CPU switch\n", ResultName(drained));
                return false;
            }
        }
    }

    /* ② 把 9 词切表包送进环并等 CP 消费。这里用 RingEnqueue/RingKick 而不是
     *    SubmitGate：SubmitGate 在超时会顺手锁存 poisoned_ 并跑一次 MMIO 诊断，而
     *    探针失败**不能**污染引擎（失败只是安全地退回 CPU 模式）。 */
    UINT32 pkt[9] = {0};
    const UINT32 dwords = BuildCpTableUpdate(pkt, target);
    Result r;
    RingLock();
    {
        UINT32 want = 0;
        r = RingEnqueue(pkt, dwords, &want);
        if (r == Result::Ok) r = RingKick(want);
    }
    RingUnlock();

    /* ③ 回读硬件 CB0.TTBR0 —— 唯一实证。 */
    const UINT64 observed = (r == Result::Ok) ? smmu_.ReadCbTtbr0() : 0ull;

    /* ④ 无论匹配与否，立刻恢复内核页表：临时 VM 马上要被销毁，CB0 绝不能留在它上面。
     *    走 CPU MMIO（ActivateVm 自带写后回读比对），即使 CP 路径坏了也有兜底。 */
    const Result back = smmu_.ActivateVm(kKernelVm);
    smmu_.NoteActiveVm(kKernelVm);
    active_vm_ = kKernelVm;
    ring_vm_ = kKernelVm;
    pending_ttbr0_ = 0;
    pending_vm_ = kKernelVm;
    cp_switch_pending_ = false;
    vm_just_switched_ = false;
    if (back == Result::Ok) {
        (void)__atomic_add_fetch(&cpu_table_switches_, 1ull, __ATOMIC_RELAXED);
    }
    DispatchUnlock();

    if (r != Result::Ok) {
        LOG_WARN(TAG_GPU, GPU_CP,
                 "cp: CP_SMMU_TABLE_UPDATE probe FAILED (submit %s), fallback to CPU switch\n",
                 ResultName(r));
        return false;
    }
    if (back != Result::Ok) {
        /* 内核页表都没能恢复：这已经不是"切表包不支持"，而是 SMMU 写口坏了。
         * 失败关闭 —— 绝不把引擎交给 Cp 模式。 */
        LOG_ERROR(TAG_GPU, GPU_CP,
                  "cp: probe could not restore kernel TTBR0 (%s); keeping CPU switch mode\n",
                  ResultName(back));
        return false;
    }
    if (observed == target) {
        (void)__atomic_add_fetch(&cp_table_switches_, 1ull, __ATOMIC_RELAXED);
        LOG_INFO(TAG_GPU, GPU_CP,
                 "cp: CP_SMMU_TABLE_UPDATE probe PASSED (ttbr0=0x%llx)\n",
                 (unsigned long long)observed);
        return true;
    }
    LOG_WARN(TAG_GPU, GPU_CP,
             "cp: CP_SMMU_TABLE_UPDATE probe FAILED (want=0x%llx got=0x%llx), "
             "fallback to CPU switch\n",
             (unsigned long long)target, (unsigned long long)observed);
    return false;
}

/* 启动自检入口。语义：**只有实证通过才用 CP 切表**。
 *   dagu-gpu-ttbr=cpu / =0        → 强制 Cpu（不探测，旧路径 100% 保持）；
 *   dagu-gpu-ttbr=cp  / =1 / 缺省 → 建临时 VM → ProbeCpTableSwitch → 销毁；
 *   任何一步失败（建不出 VM、探针失败、回读不匹配）→ fail-closed 维持 Cpu。
 * 临时 VM 用 CreateVm("ttbr-probe") 分配、DestroyVm 回收：它只含共享的内核子树，
 * 但已经是一份**独立根表 + 独立 ASID**，足以验证"CP 能把 CB0 切到另一张表"。 */
BOOL A650Cp::StartupTtbrProbe()
{
#ifdef DAGU_GPU_KERNEL
    if (!ready_) return false;
    /* 已有的显式选择（重复调用时）：已经定成 Cp 就直接返回，不重复建/销 VM。 */
    if (ttbr_mode_ == TtbrSwitchMode::Cp) return true;

    CHAR8 want[16] = {0};
    const BOOL has_arg = PE_parse_boot_argn("dagu-gpu-ttbr", want, sizeof(want));
    if (has_arg && (BootArgIs(want, "cpu") || BootArgIs(want, "0"))) {
        SetTtbrSwitchMode(TtbrSwitchMode::Cpu);
        LOG_INFO(TAG_GPU, GPU_CP,
                 "dagu-gpu-ttbr=%s: CPU table switching forced (no probe)\n", want);
        return false;
    }
    if (has_arg && !BootArgIs(want, "cp") && !BootArgIs(want, "1")) {
        LOG_WARN(TAG_GPU, GPU_CP,
                 "dagu-gpu-ttbr=%s unknown (cpu|cp|0|1); probing CP table switch anyway\n", want);
    }

    UINT32 probe_vm = kKernelVm;
    const Result created = smmu_.CreateVm(0, "ttbr-probe", &probe_vm);
    if (created != Result::Ok || probe_vm == kKernelVm) {
        SetTtbrSwitchMode(TtbrSwitchMode::Cpu);
        LOG_WARN(TAG_GPU, GPU_CP,
                 "cp table switch probe skipped (temporary vm unavailable: %s); CPU mode stays\n",
                 ResultName(created));
        return false;
    }
    const BOOL ok = ProbeCpTableSwitch(probe_vm);
    smmu_.DestroyVm(probe_vm);
    if (ok) {
        SetTtbrSwitchMode(TtbrSwitchMode::Cp);
        LOG_INFO(TAG_GPU, GPU_CP,
                 "ttbr switch mode: cp (probe vm=%u passed; VmDrain removed from cross-process submit)\n",
                 probe_vm);
    } else {
        SetTtbrSwitchMode(TtbrSwitchMode::Cpu);
        LOG_INFO(TAG_GPU, GPU_CP, "ttbr switch mode: cpu (fail-closed after failed probe)\n");
    }
    return ok;
#else
    /* host 构建没有 PE、也没有真正的 CB0.TTBR0 写口：不探测，行为与 v115b 一致。 */
    return false;
#endif
}

/* P0 止血遥测：WPTR 写 / fenced 重试 / 最终失败。三个计数器都由 __atomic_add_fetch
 * 递增，这里只取一份 relaxed 快照（遥测不要求跨字段一致，也不许在这条路径上加锁）。 */
VOID A650Cp::WptrRetryStats(UINT64 *writes, UINT64 *retries, UINT64 *fails) const
{
    if (writes) *writes = __atomic_load_n(const_cast<UINT64 *>(&wptr_writes_), __ATOMIC_RELAXED);
    if (retries) *retries = __atomic_load_n(const_cast<UINT64 *>(&wptr_retries_), __ATOMIC_RELAXED);
    if (fails) *fails = __atomic_load_n(const_cast<UINT64 *>(&wptr_fails_), __ATOMIC_RELAXED);
}

Result A650Cp::Init()
{
    if (ready_) return Result::Ok;
#ifdef DAGU_GPU_KERNEL
    /* M5：异步提交开关（dagu-gpu-async=1，缺省 0 = 沿用同步等待）。
     * 1 时 SubmitIbs 只把包入环就返回，完成等待交给客户端 WaitFence（真中断或轮询）；
     * 0 时和以前完全一样：入环后在 SubmitIbs 里等 fence 落地。切回 0 是唯一需要的回退手段。 */
    {
        INT32 want_async = 0;
        if (PE_parse_boot_argn("dagu-gpu-async", &want_async, sizeof(want_async)) && want_async != 0) {
            async_ = true;
        }
        LOG_INFO(TAG_GPU, GPU_CP, "submit mode: async=%u (dagu-gpu-async, 0=synchronous)\n",
                 async_ ? 1u : 0u);
    }
#endif
    if (!AllocBuffer(&sqe_, kSqeBytes, kSqeIova) ||
        !AllocBuffer(&ring_, kRingBytes, kRingIova) ||
        !AllocBuffer(&memptrs_, kMemptrsBytes, kMemptrsIova) ||
        !AllocBuffer(&scratch_, kScratchBytes, kScratchIova)) {
        LOG_ERROR(TAG_GPU, GPU_CP, "buffer allocation failed\n");
        return Result::MemoryFailed;
    }
    if (smmu_.MapUnpriv(kSqeIova, sqe_.pa, kSqeBytes) != Result::Ok ||
        smmu_.MapUnpriv(kRingIova, ring_.pa, kRingBytes) != Result::Ok ||
        smmu_.MapUnpriv(kMemptrsIova, memptrs_.pa, kMemptrsBytes) != Result::Ok ||
        smmu_.MapUnpriv(kScratchIova, scratch_.pa, kScratchBytes) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_CP, "smmu map failed\n");
        return Result::SmmuFailed;
    }
    LOG_DEBUG(TAG_GPU, GPU_CP,
              "buffers: sqe pa=0x%llx(0x%llx) ring pa=0x%llx(0x%llx) memptrs pa=0x%llx(0x%llx) "
              "scratch pa=0x%llx(0x%llx)\n",
              (unsigned long long)sqe_.pa, (unsigned long long)kSqeBytes,
              (unsigned long long)ring_.pa, (unsigned long long)kRingBytes,
              (unsigned long long)memptrs_.pa, (unsigned long long)kMemptrsBytes,
              (unsigned long long)scratch_.pa, (unsigned long long)kScratchBytes);
    Result r = LoadSqe();
    if (r != Result::Ok) return r;
    r = HwInit();
    if (r != Result::Ok) return r;
    r = RingProgram();
    if (r != Result::Ok) return r;
    /* CP_SQE_INSTR_BASE must be programmed before CP_SQE_CNTL starts the SQE
     * (NativeAdrenoCpInit.cpp:44-49; Linux a6xx_rb_start). */
    io_.Write(Window::Gpu, kCpSqeInstrBase * 4, (UINT32)kSqeIova);
    io_.Write(Window::Gpu, kCpSqeInstrBaseHi * 4, (UINT32)(kSqeIova >> 32));
    io_.Barrier();
    io_.Write(Window::Gpu, kCpSqeCntl * 4, 1);
    io_.Barrier();
    LOG_DEBUG(TAG_GPU, GPU_CP, "sqe base=0x%llx cntl=1\n", (unsigned long long)kSqeIova);

    r = SubmitMeInit();
    if (r != Result::Ok) return r;
    __atomic_store_n(&poisoned_, false, __ATOMIC_RELEASE);
    vm_just_switched_ = false;   /* 初始化期的 TTBR0 写入不需要栅栏 */
    poison_rejects_ = 0;
    ring_full_logs_ = 0;
    /* M5 补强：异步停滞诊断状态必须从"没有任何未退休提交"起步。上一次生命周期
     * （或一次失败的 Init 重试）留下的水位/时间戳会把新实例第一笔提交直接判成停滞。 */
    last_progress_ns_ = 0;
    last_retire_seen_ = 0;
    stall_diag_done_ = false;
    last_seq_ = 0;
    last_ib_count_ = 0;
    last_ib0_iova_ = 0;
    last_ib0_bytes_ = 0;
    ready_ = true;
    LOG_INFO(TAG_GPU, GPU_CP, "CP ready: sqe=%lluB ring=%lluB rptr=%u wptr=%u consumed=%u\n",
             (unsigned long long)kSqeBytes, (unsigned long long)kRingBytes,
             rptr_, wptr_, consumed_ ? 1u : 0u);
    return Result::Ok;
}

#ifndef DAGU_GPU_KERNEL
/* ---- host 单测辅助（不参与内核构建）-------------------------------------------------
 * 真机上 memptrs 是 CP 的写区（fence 由 CACHE_FLUSH_TS 写、rptr shadow 由 CP 追 wptr），
 * host 没有 CP，所以测试需要一个受控的写口来把「GPU 侧已完成 / 环已消费」造出来。
 * 这两个函数不碰寄存器、不碰锁：只写 memptrs，与 CP 的行为完全同构。 */
VOID A650Cp::HostWriteFenceForTest(UINT32 seq)
{
    if (!memptrs_.cpu) return;
    static_cast<volatile UINT32 *>(memptrs_.cpu)[kFenceOffset / 4] = seq;
    io_.Barrier();
}

VOID A650Cp::HostDrainRingForTest()
{
    if (!memptrs_.cpu) return;
    /* +0 = CP 写的 rptr shadow；设成 wptr_ 等价于“CP 已经把环里所有包消费完”。 */
    static_cast<volatile UINT32 *>(memptrs_.cpu)[0] = wptr_;
    io_.Barrier();
}

/* 把 memptrs[0]（CP 写的 rptr shadow）设成任意值。真机上这是 CP 自己写的；越界用例
 * 需要造出"CP 回了不可能指针"，验证 RingSpaceFor 是 fail-closed 而不是把它当"环空"。 */
VOID A650Cp::HostSetRptrForTest(UINT32 rptr)
{
    if (!memptrs_.cpu) return;
    static_cast<volatile UINT32 *>(memptrs_.cpu)[0] = rptr;
    io_.Barrier();
}
#endif

} // namespace dagu_gpu
