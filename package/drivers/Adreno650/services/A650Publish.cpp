/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 服务发布面：A650AcceleratorService（普通服务与 AGXAccelerator 共用同一份 user client
 * 创建逻辑）、PublishAccelerator、内核内提交路径自测、addon 取证。
 * SK-02：AGXDeviceUserClient 拆到 A650UserClient.cpp，诊断助手拆到 diag/A650Diag.cpp。 */
#include "A650Accelerator.h"
#include "A650Abi.h"
#include "A650BoArena.h"
#include "A650StatusPage.h"   /* v116 seqlock 写入器：内核与 host 单测共用的唯一实现 */
#include "A650Retire.h"       /* v116 退休去重判据：内核与 host 单测共用的唯一实现 */
#include "A650DcvsCore.h"      /* GAP-15：DCVS 纯策略核（host/kernel 共用） */
#include "GpuDevice.h"
#include "debug/DebugUtil.h"
/* ISR 记账（irq/A650Irq.cpp）：dagu_gpu_get_irq_stats() 的读源。本头不引 kern 头，
 * 所以两个构建（内核 / host 单测）都能直接用。 */
#include "A650IrqShared.h"
/* GAP-22 Phase 2：每连接 VA 窗的编译期守卫只需要 A650ServiceState.h 里的
 * kClientVaStart/kClientVaSize（13 槽切窗时代对 kL3Slots 的依赖已随切窗一起删除）。 */
#ifdef DAGU_GPU_KERNEL

#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>   /* gIOCatalogue->addDrivers：运行时登记 personality */
#include <libkern/OSKextLib.h>                  /* OSKextLoadKextWithIdentifier */
#include <libkern/c++/OSMetaClass.h>            /* getMetaClassWithName / getClassSize */   /* attach() 需要完整的 IOPlatformExpert 类型 */
#include <kern/task.h>                          /* task_pid()                    —— kern/task.h:1261 */
#include <mach/mach_time.h>                     /* mach_absolute_time()          —— mach_time.h:55 */
#include <kern/clock.h>                         /* absolutetime_to_nanoseconds() —— clock.h:242 */
/* HWMonitor v3（package/Common/hwmonitor）：`gpu.*` 只读节点的注册门面。注册而不是新增
 * sysctl OID —— HWMonitor 核心不认识 GPU，本服务也不认识 HWMonitor 的消费者。 */
#include "hwmonitor/HWMonitor.h"
/* OS-coupled Metal plugin names and sandbox whitelist (package/_SysHook profiles)：同一个
 * IORegistry 实例在 AGXAccelerator.cpp 与这里两处发布，属性值只有这一份真源。 */
#include "core/SysHook/SysHook.h"
/* v116：退休线程与等待者的阻塞原语（assert_wait_timeout / thread_block /
 * kernel_thread_start / IOLockSleep）。风格照 cp/A650Submit.cpp 的 FenceSleepOnce。 */
#include <kern/sched_prim.h>                    /* assert_wait_timeout / thread_block */
#include <kern/thread.h>                        /* kernel_thread_start / thread_deallocate */
#include <mach/clock_types.h>                   /* NSEC_PER_MSEC */
/* 启动参数解析 **不要在这里重复声明**：上面的 <IOKit/IOPlatformExpert.h> 已经把
 * <pexpert/pexpert.h> 的官方声明拉进来（pexpert.h:347
 * `extern boolean_t PE_parse_boot_argn(const char *, void *, int)`）。
 * extern "C" 下参数相同、只差返回值（BOOL=bool vs boolean_t=int）不能重载，
 * 本地再声明一次会直接编译失败（内核实测：functions that differ only in their
 * return type cannot be overloaded）。 */
#endif
#include "A650ServiceState.h"
#include "A650Diag.h"
#include "AGXDeviceUserClient.h"
#endif

#ifdef DAGU_GPU_KERNEL
extern "C" void dagu_gpu_monitor_register_nodes(void);
#endif

namespace dagu_gpu {

/* =====================================================================================
 * v118（1/2）：显示 fence-watch 强符号 + 退休预刷开关
 * =====================================================================================
 * 这两件事都放在这里，因为**两个构建都必须编译它们**（host 单测直接钉契约）：
 *
 * 1) `native_adreno_register_display_wake` / `arm` / `disarm` 的**强定义**。
 *    显示端看到的是 `__attribute__((weak_import))` 声明
 *    （../UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:310-312；脚本侧的
 *    弱桩是同一份签名，scripts/dagu/dagu-gop-display.py:176-178），所以这里**逐字节**
 *    必须一致 —— 差一个参数类型，链接期就不会覆盖弱桩，显示端永远走 2 ms 轮询：
 *        void native_adreno_register_display_wake(void (*)(void *), void *);
 *        void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool);
 *        void native_adreno_disarm_display_watch(void);
 *    参考实现逐字同签名（../UniXNU/drivers/Adreno740/NativeAdrenoSubmit.cpp:307-324）；
 *    那个实现与显示端都**没有** `unregister`：注销走 register(NULL, NULL)。
 *    状态机**不在这里**，在 kernel/irq/A650Irq.cpp（触发点可能在硬中断上下文，
 *    绝不可拿 IOLock）；本层只做 C ABI 转发，于是 kernel/ 对 services/ 仍然零依赖。
 *
 * 2) `dagu-gpu-retire-flush`（默认 0）的判定。0 = 退休线程不再在 ISR 唤醒路径上
 *    抢跑 1.30 ms 的 `dc civac`（维护留给真正要读像素的 CPU 线程，WaitFence 里照做）；
 *    1 = 完整恢复 v117 行为。判定是纯整数比较，host 单测可以直接钉住。
 */
namespace {
/* boot-arg 解析后由 InitV116RetireQueue() 经 RetireSetFlushEnabled() 写；默认 0。
 * 常量初始化 => 不产生静态构造器。 */
UINT32 gRetireFlushOn = 0u;
/* 退休环 128 槽的高水位：flush=0 时唯一"热路径之外"的强制清理门限之一（另一个是
 * 20 ms 空闲节拍）。留 32 槽余量，避免真的撞到环满后降级成全量刷。 */
constexpr UINT32 kRetireHighWaterV118 = 96u;
} // namespace

VOID RetireSetFlushEnabled(BOOL on)
{
    __atomic_store_n(&gRetireFlushOn, on ? 1u : 0u, __ATOMIC_RELAXED);
}

BOOL RetireFlushEnabled()
{
    return __atomic_load_n(&gRetireFlushOn, __ATOMIC_RELAXED) != 0u;
}

/* 退休线程这一次唤醒要不要真的跑一轮 RetireCompletedJobs()：
 *   flush=1        -> 永远跑（v117：每响一次就把 scoped cache 维护做完）。
 *   flush=0（默认） -> 只有两种**非热路径**情况才跑：
 *       (a) pending >= kRetireHighWaterV118：环快满了必须清，否则 RecordSubmittedJob
 *           会降级成全量 acquire（代价比提前清更大）；
 *       (b) timed_out：20 ms 兜底节拍（没人调 WaitFence 时的唯一清理机会）。
 * 热路径滑屏（每帧一响、环里几笔）时两条都不成立 => 0 抢占、不刷 cache。 */
BOOL RetireShouldPreflush(BOOL timed_out, UINT32 pending)
{
    if (RetireFlushEnabled()) return true;
    if (timed_out) return true;
    return pending >= kRetireHighWaterV118;
}

/* ---- 显示端的三个 extern "C" 弱符号的**强定义**（签名逐字对齐参考实现/显示端）---- */
extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)
{
    irq::RegisterDisplayWake(cb, ctx);
}

extern "C" void native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target,
                                                uint32_t globalTarget, bool useSurface)
{
    irq::ArmDisplayWatch((UINT32)r0Target, (UINT32)r1Target, (UINT32)globalTarget,
                         useSurface ? true : false);
}

extern "C" void native_adreno_disarm_display_watch(void)
{
    irq::DisarmDisplayWatch();
}

/* Query/GetDeviceInfo（方法 15）的 A650 硬件事实：内核 PublishAccelerator 与 host
 * 单测共用这一份填充逻辑，避免两处各写一遍导致 ABI 漂移。 */
VOID FillDeviceInfoAbi(abi::DeviceInfo *out)
{
    if (!out) return;
    *out = abi::DeviceInfo{};
    /* chip_id 必须是硬件/DTS 的 ADRENO_CHIPID，而不是 freedreno 设备表的编码：
     * SM8250 的 qcom,chipid = 0x06050002（参考实现 A650Gmu.h:21 注释 "DTS qcom,chipid"；
     * kgsl 把该值原样上报给用户态，adreno.c:2597-2600）。
     * 本装置的 GPU 节点仍未启用、仓内也没有 qcom,chipid（dts/dagu.dts:101-116），
     * 硬件值取自同 SoC 参考实测
     * （GpuProbe.cpp:1041、1047）。Turnip 只用高 3 字节算 gpu_id
     * （tu_knl_darwin.cc:2595-2598）⇒ 650，与 Mesa 表项 GPUId(650) 的
     * 0x060500ff（freedreno_dev_info.py:75，低字节 0xff 是 patch 通配位）按 gpu_id
     * 匹配（freedreno_dev_info.c:28-31），因此换值不会失配。 */
    out->chip_id = 0x06050002u;            /* ADRENO_CHIPID（DTS qcom,chipid） */
    /* GMEM 1152 KiB = 0x120000：vendor adreno-gpulist.h:1228 的 a650 组
     * .gmem_size = SZ_1M + SZ_128K（注释 verified 1152kB；a650v2 同值 :1257），
     * kgsl 原样上报（adreno.c:2600）；Mesa 设备表不含 gmem_size，由内核查询
     * （tu_knl_drm_msm.cc:64-76）。a620 组才是 512K（adreno-gpulist.h:1062）。 */
    out->gmem_bytes = 0x120000u;
    out->gmem_base = 0;
    /* hw_init 写 UCHE_TRAP_BASE = 0x0001fffffffff000（adreno_a6xx.c:446-447；
     * 参考实现 GpuProbe.cpp:645），Turnip 直接消费（tu_knl_darwin.cc:2605），
     * kgsl 后端读不到时也用同一常量兜底（tu_knl_kgsl.cc:1828-1832）。 */
    out->uche_trap_base = 0x1fffffffff000ull;
    /* va_start/va_size 必须是我们真正允许映射的 BO 窗口：官方插件第一次 BoMap
     * 就拿它当基址，填 0 会让它把 BO 映到 0 地址。 */
    out->va_start = A650BoArena::WindowStart();
    out->va_size = A650BoArena::WindowBytes();
    /* Mesa freedreno A650 表项：highest_bank_bit = 16（freedreno_devices.py:531）。
     * A650 条目没有覆盖 ubwc_swizzle / macrotile_mode，继承 A6xxGPUInfo 的构造默认
     * （freedreno_dev_info.py:138-139）：ubwc_swizzle = 0x6、macrotile_mode = 1。
     * 同 SoC 参考实测一致（GpuProbe.cpp:1047-1048）；Mesa 的 kgsl 后端对 UBWC 4.0
     * 也是 swizzle 0x6 + 八通道（tu_knl_kgsl.cc:1903-1907）。 */
    out->highest_bank_bit = 16;
    out->ubwc_swizzle = 6;                 /* level1 不置位，level2|level3 */
    out->macrotile_mode = 1;               /* 1 = 八通道 */
    /* A650 硬件为 UBWC 4.0（与参考实现一致）；旧值 0 只是未填的 fallback。 */
    out->ubwc_version = 4;
    out->flags = abi::kDeviceClientIova;   /* 客户端自己选 BO 地址（BoMap 的 iova） */
    out->reserved = 0;
}

/* GAP-15：DCVS 运行期共享状态（host 构建也定义，A650Submit.cpp 两个构建都引用）。
 * 一律 __atomic_* 访问，不产生静态构造器。 */
namespace dcvs {
UINT64 gLastSubmitNs = 0u;
UINT32 gCurPerfIndex = kTopPerf;
UINT32 gCurFreqMhz = kTopMhz;
UINT32 gDcvsTopPerf = kTopPerf;
UINT32 gDcvsFused = 0u;
UINT32 gDcvsWake = 0u;
UINT64 gDcvsSwitches = 0u;
UINT64 gDcvsErrs = 0u;
volatile UINT32 gDcvsEvent = 0u;
} // namespace dcvs

#ifdef DAGU_GPU_KERNEL
/* kern_exec.c 里的 GPU addon 全局计数器（非 static）。用来判断 addon 的写入与两处挂载
 * 到底成不成——这是"daemon 为什么没起来"唯一现成的内核侧证据。 */
extern "C" {
extern volatile int native_gpu_addon_stage;
extern volatile int native_gpu_addon_status;
extern volatile int native_gpu_addon2_stage;
extern volatile int native_gpu_addon2_status;
extern volatile int native_gpu_addon_files;
extern volatile int native_gpu_addon_written;
extern volatile int native_gpu_addon_failed;
extern volatile int native_gpu_addon_error;
}

/* 加速器 TU（service/AGXAccelerator.cpp，由 scripts/dagu/dagu-gpu-accelerator.py 单独编译）
 * 暴露的两个 C 入口。未参与链接时（例如只跑 host 测试或该构建步骤没跑）弱引用为空，
 * 发布方会退回普通 IOService，绝不会因为缺这一步而起不来。 */
extern "C" IOService *dagu_accelerator_create(void) __attribute__((weak_import));
extern "C" void dagu_accelerator_set_new_user_client(void *fn) __attribute__((weak_import));

PublishedInfo gInfo{};
A650BoArena gArena{};
GpuDevice *gDevice = nullptr;
UINT32 gFenceSeq = 0;

/* =====================================================================================
 * v116 Phase 2：每作业退休队列 + WaitFence 去重 + 4 KiB 只读状态页
 * =====================================================================================
 * v115b 真机 Perfetto 的头号瓶颈：`CacheMaint` 在 3.3 s 窗口里占 2.63 s（85%+ CPU）。
 * 结构原因是三件事叠在一起：
 *   ① 每次 Submit 之前无条件对**本连接全部**导入 BO 做全量 `dc civac`；
 *   ② Submit 之后 Turnip/显示端每帧还要调 3~4 次 WaitFence，每次又全量刷一遍；
 *   ③ 这几次调用之间没有任何去重，同一批像素可能被刷 4 遍。
 * v116 的对策，一一对应：
 *   ① manifest（方法 19）在提交时就把"这一笔碰了哪些 BO 的哪些页、是读还是写"给全，
 *      于是只需按子区间刷（A650BoArena::PublishImportedScoped / AcquireImportedScoped）；
 *   ② 退休时按**作业**处理：提交时登记、退休时执行，一条提交只刷一次；
 *   ③ `gSoftwareRetired` 水位 + 单线程串行标志：同一批 fence 只做一次，
 *      后到的线程做一次整数比较就 0 µs 返回。
 *
 * 锁序（这条是死锁红线，必须记牢）：
 *   `gRetireLock` 是**叶子之后的第一层**：进它之前先读 `cp->FenceProgress()` /
 *   `cp->IsPoisoned()`（两者都不拿任何锁，只做 atomic/volatile 读），并且**绝不**
 *   在持有 `gRetireLock` 的情况下进 `cp.dispatch_lock_`。真正的 cache 维护
 *   （`gArena.AcquireImportedScoped`，内部会拿 arena 锁）一律在锁**外**做。
 *   这样 arena 锁 / dispatch 锁 / retire 锁三者之间不存在任何反向边，AB-BA 不可能。
 */
namespace {

constexpr UINT32 kRetireRingCap   = 128;   /* 退休环槽位（静态 BSS，**绝不放内核栈**） */
constexpr UINT32 kRetireWritesMax = 16;    /* 每作业记录的 GPU-WRITE 条目上限 */
constexpr UINT32 kRetireCompCap   = 8;     /* 环满时降级补偿表的槽位 */
constexpr UINT32 kRetireSliceMs   = 20;    /* 退休线程的兜底节拍（被 ISR 唤醒则立刻提前） */

/* 一笔已签发、尚未做退休后 cache 维护的作业。
 * `writes[]` 只存 `access & 2u`（GPU WRITE）的条目 —— 纯读的东西在退休时不需要让
 * CPU 看见任何变化，存进来只是浪费空间。 */
struct PendingRetireJob {
    BOOL valid;
    UINT32 fence;
    const VOID *owner;           /* AGXDeviceUserClient*，只做**指针比较**，绝不解引用 */
    BOOL full_acquire;           /* 非 manifest 提交 / 写条目超上限 ⇒ 退回全量路径 */
    UINT32 write_count;          /* 0..kRetireWritesMax */
    ScopedAccess writes[kRetireWritesMax];
};

/* 环满时的降级补偿：那一笔的精确写集合已经丢了，退休到它的 fence 时退回**全量**
 * acquire（全量是精确的超集，所以正确；代价只是那一笔多刷一点）。 */
struct RetireComp {
    BOOL valid;
    const VOID *owner;
    UINT32 fence;                /* 触发点：hw_retired 越过它时做一次全量 */
};

PendingRetireJob gRetireRing[kRetireRingCap]{};
RetireComp       gRetireComp[kRetireCompCap]{};
UINT32 gRetireHead      = 0;     /* 最老作业的下标（FIFO：fence 单调递增） */
UINT32 gRetireCount     = 0;
UINT32 gSoftwareRetired = 0;     /* 已完成 cache 维护的最高 fence（水位） */
BOOL   gRetireInFlight  = FALSE; /* 有线程正在锁外做维护：其它线程等它，别重复刷 */
UINT64 gRetireJobs      = 0;     /* 真正处理过的作业数（遥测） */
UINT64 gStatusPub       = 0;     /* 状态页 seqlock 发布次数（遥测） */
UINT32 gRetireDegraded  = 0;     /* 环满而降级为全量补偿的作业数（正常应为 0） */
IOLock *gRetireLock     = nullptr;
volatile UINT32 gRetireWorkerRun = 0;   /* 退休线程的存活标志 */
volatile UINT32 gRetireWake      = 0;   /* 退休线程/等待者的事件令牌（只取地址用） */

/* 特性开关（`dagu-gpu-manifest` / `-manifest-seed` / `-status-page`，默认全开）。 */
BOOL gManifestOn    = TRUE;
BOOL gManifestSeedOn = TRUE;
BOOL gStatusPageOn  = TRUE;

/* 4 KiB 只读状态页：内核自己分配、清零，`clientMemoryForType` 只读映射出去。
 * `gStatusLine` 是同一块内存的字/结构视图（seqlock 写）。 */
IOBufferMemoryDescriptor *gStatusPage = nullptr;
volatile abi::SharedStatus *gStatusLine = nullptr;

VOID RetireLockAcquire()
{
    if (gRetireLock) IOLockLock(gRetireLock);
}

VOID RetireLockRelease()
{
    if (gRetireLock) IOLockUnlock(gRetireLock);
}

/* 把当前水位按 seqlock 严格顺序写进状态页。**必须在 gRetireLock 内调用**：
 * 这样"seq 变奇 → 写 payload → seq 变偶"与软件水位的推进是同一批原子事件的顺序，
 * 用户态永远读不到"半个快照"。
 *
 * 顺序参考官方 NativeAdrenoPublish.cpp:254-274：seq+1（奇）→ RELEASE 栅栏 →
 * 逐字段 RELAXED 写 → seq+2（偶）RELEASE。用户态看到**偶数** seq 才算有效快照。 */
VOID PublishSharedStatusLocked(UINT32 issued, UINT32 retired, bool poisoned)
{
    volatile abi::SharedStatus *p = gStatusLine;
    if (!p) return;
    UINT32 flags = 0;
    if (poisoned) {
        flags |= (UINT32)abi::kStatusPoisoned;
    } else if (__atomic_load_n(&irq::gIrqReady, __ATOMIC_RELAXED)) {
        /* 真中断在供 retire 事件：用户态可以据此决定"继续睡/改为轮询"。 */
        flags |= (UINT32)abi::kStatusIrqRetire;
    }
    /* fault_epoch / suspends 直接取 CP 的计数器（纯 CPU 侧计数，不碰 MMIO）。
     * recovery_epoch 这一代还没有 GPU 复位通道，按官方语义填 0 = 从未恢复过。 */
    UINT64 faults = 0, suspends = 0;
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    GpuCp *cp = dev ? dev->Cp() : nullptr;
    if (cp) cp->Status(&faults, &suspends);

    /* 顺序（seq 奇 → payload → seq 偶）只有一个实现：A650StatusPage.h 的
     * PublishStatusSnapshot()。host 单测直接对同一函数钉时序，避免"两处拷贝各写一遍"。 */
    PublishStatusSnapshot(p, flags, issued, retired,
                          (UINT32)faults, (UINT32)suspends);
    ++gStatusPub;
}

/* 登记一条"这一笔的精确写集合丢了"的降级记录（**锁内**调用）。
 * 同一个 owner 多条合并到**最小**的 fence：全量 acquire 与 fence 无关（它刷的是
 * 全部映射），所以在最早的那个 fence 触发最保守。 */
VOID AddCompensationLocked(const VOID *owner, UINT32 fence)
{
    if (!owner) return;
    for (UINT32 i = 0; i < kRetireCompCap; ++i) {
        if (gRetireComp[i].valid && gRetireComp[i].owner == owner) {
            if ((INT32)(fence - gRetireComp[i].fence) < 0) gRetireComp[i].fence = fence;
            return;
        }
    }
    for (UINT32 i = 0; i < kRetireCompCap; ++i) {
        if (gRetireComp[i].valid) continue;
        gRetireComp[i].valid = TRUE;
        gRetireComp[i].owner = owner;
        gRetireComp[i].fence = fence;
        return;
    }
    /* 补偿表也满了（128 笔在途 + 9 个不同 owner 同时溢出 ⇒ CP 已经死到不行）。
     * 丢掉**最晚**的触发点（保留最早的，最保守），并把这件事计数暴露出去。 */
    UINT32 pick = 0;
    for (UINT32 i = 1; i < kRetireCompCap; ++i) {
        if ((INT32)(gRetireComp[i].fence - gRetireComp[pick].fence) > 0) pick = i;
    }
    gRetireComp[pick].owner = owner;
    gRetireComp[pick].fence = fence;
    ++gRetireDegraded;
}

/* v118：ISR 侧"读硬件已退休 fence"的钩子实现（irq::RetiredFenceReader）。
 * 只做 ready/中毒检查 + 一次 volatile DRAM 读（A650Cp::FenceProgress 的全部内容），
 * 无锁、不分配、不碰 MMIO => 可以在 primary interrupt 上下文里调用。
 * 生命周期：只读 gDevice / cp 的指针，二者是内核生命周期的对象（DaguGpuEntry.cpp:69）；
 * 卸载路上 A650Irq::Release() 先把 ISR 目标置 inactive，GpuDevice::Stop() 才 delete
 * cp_，所以扣在中断里的这次调用只会在设备活着时发生。 */
BOOL ReadRetiredForIrq(UINT32 *retired)
{
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    GpuCp *cp = dev ? dev->Cp() : nullptr;
    if (!cp) return FALSE;
    UINT32 issued = 0;
    UINT32 hw = 0;
    if (!cp->FenceProgress(&issued, &hw)) return FALSE;   /* 未就绪 / 中毒：不可信 */
    if (retired) *retired = hw;
    return TRUE;
}

/* v118：退休线程的**极轻量**进展发布（`dagu-gpu-retire-flush=0` 时的默认动作）。
 *
 * 只做三件几乎不花 CPU 的事：读一次硬件 retired、把水位通知给显示 watch、用**软件水位**
 * 重发布状态页。**绝不**碰 gArena / 退休环 => 一次 dc civac 都不做，热路径上不再抢占
 * backboardd 的 FenceWait 睡眠（v117 里那次 1.30 ms 的急切预刷就是它）。
 *
 * 正确性：状态页 global_retired 的语义是"cache 维护已经做完的水位"（gSoftwareRetired），
 * **不是** hw_retired。所以这里只报软件水位：用户态据此跳过 WaitFence 时，读到的号
 * 一定已经刷完；hw 领先的那几笔，等真正的 WaitFence/兜底退休去推进（绝不让 CPU 读者
 * 因为"号到了、cache 没刷"而看到陈旧像素）。 */
VOID PublishRetireProgressOnly()
{
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    GpuCp *cp = dev ? dev->Cp() : nullptr;
    UINT32 issued = 0;
    UINT32 hw = 0;
    const BOOL have = (cp != nullptr) && cp->FenceProgress(&issued, &hw);
    const bool poisoned = (cp != nullptr) && cp->IsPoisoned();
    if (have) {
        irq::NoteRetiredFence(hw);          /* 显示 watch 的另一条投递路径 */
    } else if (poisoned) {
        irq::ForceDisplayFenceWatch();      /* CP 死了：绝不让显示端死等 */
    }
    RetireLockAcquire();
    PublishSharedStatusLocked(issued, gSoftwareRetired, !have || poisoned);
    RetireLockRelease();
}

/* 退休线程：被 ISR（`&irq::gFenceEvent` 的 thread_wakeup）或 20 ms 兜底节拍唤醒。
 *
 * v118（1/2）：醒来之后**不再无条件**推进 cache 维护。`dagu-gpu-retire-flush=0`
 * （默认）时，热路径（ISR 唤醒）只做 PublishRetireProgressOnly()：读一次水位、通知
 * 显示 watch、重发状态页，一个字节的 cache 都不刷。真正的维护由三处保证：
 *   ① 任何 CPU 线程的 WaitFence -> RetireCompletedJobs()（要读像素的人自己负责刷）；
 *   ② 环里积到 96/128 槽（顺带避免 RecordSubmittedJob 被逼降级成全量刷）；
 *   ③ 20 ms 空闲节拍（没人调 WaitFence 时的唯一清理机会，也保证长跑不溢出）。
 * `=1` 时完全回到 v117：每次唤醒都 RetireCompletedJobs()。
 *
 * "这次是兜底节拍还是 ISR 唤醒"用**实际等待时长**判断，不依赖 THREAD_* 返回码常量：
 * 那些常量的名字/取值不值得让一个帧率补丁去赌某个 XNU 头版本。 */
VOID GpuRetireThread(VOID *, wait_result_t)
{
    while (__atomic_load_n(&gRetireWorkerRun, __ATOMIC_ACQUIRE)) {
        const UINT64 began = mach_absolute_time();
        assert_wait_timeout((event_t)(UINTPTR)&irq::gFenceEvent, THREAD_UNINT,
                            kRetireSliceMs, NSEC_PER_MSEC);
        (void)thread_block(THREAD_CONTINUE_NULL);
        const UINT64 ended = mach_absolute_time();
        UINT64 waited_ns = 0;
        if (ended > began) absolutetime_to_nanoseconds(ended - began, &waited_ns);
        /* 3/4 个 slice：留出调度抖动，同时与"每帧一响"（通常 < 10 ms）拉开数量级。 */
        const BOOL idle = waited_ns >= ((UINT64)kRetireSliceMs * NSEC_PER_MSEC * 3u) / 4u;
        const UINT32 pending = __atomic_load_n(&gRetireCount, __ATOMIC_RELAXED);
        if (RetireShouldPreflush(idle, pending)) {
            RetireCompletedJobs();
        } else {
            PublishRetireProgressOnly();
        }
    }
    __atomic_store_n(&gRetireWake, 0u, __ATOMIC_RELEASE);
}

/* 读 v116/v118 的 boot-arg（默认：manifest/seed/status_page 全开，retire_flush 关、
 * display_wake 开），并建退休锁、分配状态页。只调用一次（PublishAccelerator）。 */
VOID InitV116RetireQueue()
{
    INT32 v = 0;
    gManifestOn = PE_parse_boot_argn("dagu-gpu-manifest", &v, sizeof(v)) ? (v != 0) : TRUE;
    /* seed 依赖 manifest：manifest 一关，方法 19 根本不会被调用，seed 也就没有意义。 */
    gManifestSeedOn = gManifestOn &&
                      (PE_parse_boot_argn("dagu-gpu-manifest-seed", &v, sizeof(v)) ? (v != 0)
                                                                                  : TRUE);
    gStatusPageOn = PE_parse_boot_argn("dagu-gpu-status-page", &v, sizeof(v)) ? (v != 0) : TRUE;
    /* v118（1/2）两个开关：
     *   dagu-gpu-display-wake（默认 1）：显示端 fence-watch 走真中断唤醒（消掉 2 ms
     *      DirectScanout 轮询）。=0 时 arm 退化为 no-op，显示端回到上游 2 ms 定时器。
     *   dagu-gpu-retire-flush（默认 0）：退休线程在 ISR 唤醒路径上**不**抢跑 cache
     *     维护；=1 完整恢复 v117 的急切预刷（回退开关）。 */
    irq::SetDisplayWakeEnabled(PE_parse_boot_argn("dagu-gpu-display-wake", &v, sizeof(v))
                                   ? (v != 0)
                                   : TRUE);
    RetireSetFlushEnabled(PE_parse_boot_argn("dagu-gpu-retire-flush", &v, sizeof(v))
                              ? (v != 0)
                              : FALSE);

    if (!gRetireLock) {
        gRetireLock = IOLockAlloc();
        if (!gRetireLock) {
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                      "v116: retire lock allocation failed; falling back to full cache maint\n");
        }
    }
    /* ---- 4 KiB 只读状态页 ----
     * `inTaskWithOptions(kernel_task, InOut, 4096, 4096)`：页归这个描述符自己
     * （v110 的 pmap_assert_free 教训：绝不用裸物理页去建用户映射）。
     * 分配后**必须清零**：getBytesNoCopy() 拿到的是未初始化的页缓存，magic/version
     * 之后写，其余字段必须先是 0（用户态可能在我们写第一版之前就来读）。 */
    if (gStatusPageOn && !gStatusPage) {
        IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, 4096, 4096);
        if (!bmd) {
            gStatusPageOn = FALSE;
            LOG_WARN(TAG_GPU, GPU_PUBLISH,
                     "v116: status page allocation failed; disabling dagu-gpu-status-page\n");
        } else {
            void *bytes = bmd->getBytesNoCopy();
            if (!bytes) {
                bmd->release();
                gStatusPageOn = FALSE;
                LOG_WARN(TAG_GPU, GPU_PUBLISH, "v116: status page has no kernel view; disabled\n");
            } else {
                __builtin_memset(bytes, 0, 4096);
                volatile abi::SharedStatus *line =
                    static_cast<volatile abi::SharedStatus *>(bytes);
                /* 首页即整块结构（64 B）；其余页保持 0，留给后续版本扩字段。 */
                line->magic   = (UINT32)abi::kStatusPageMagic;
                line->version = (UINT32)abi::kStatusPageVer;
                line->seq     = 0;
                gStatusPage = bmd;
                gStatusLine = line;
            }
        }
    }
    LOG_INFO(TAG_GPU, GPU_PUBLISH,
             "v116: manifest=%u seed=%u status_page=%u retire_ring=%u "
             "display_wake=%u retire_flush=%u "
             "(dagu-gpu-manifest/-manifest-seed/-status-page/-display-wake/-retire-flush)\n",
             gManifestOn ? 1u : 0u, gManifestSeedOn ? 1u : 0u, gStatusPageOn ? 1u : 0u,
             (UINT32)kRetireRingCap, irq::DisplayWakeEnabled() ? 1u : 0u,
             RetireFlushEnabled() ? 1u : 0u);
}

/* 起退休线程（PublishService 成功之后调，只起一次）。 */
VOID StartV116RetireWorker()
{
    if (__atomic_exchange_n(&gRetireWorkerRun, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(GpuRetireThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gRetireWorkerRun, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                  "v116: retire worker refused rc=%d; WaitFence will retire inline\n",
                  (INT32)created);
        return;
    }
    /* 启动者的引用立刻交还：停止路径靠 gRetireWorkerRun，不做 join（XNU 没有这个 API）。 */
    thread_deallocate(worker);
    LOG_INFO(TAG_GPU, GPU_PUBLISH,
             "v116: retire worker started (slice=%u ms, event=irq::gFenceEvent)\n",
             (UINT32)kRetireSliceMs);
}

/* =====================================================================================
 * GAP-15：运行期 DCVS 后台线程（`dagu-gpu-dcvs=1` 才启动，默认 0）
 * =====================================================================================
 * 所有 GMU HFI 切频都只在这里串行执行（A650GmuAdapter::SetGxPerfIndex 内部再拿
 * 独立 hfi_lock_）；SubmitIbs/ISR 只写 gLastSubmitNs + 置 gDcvsWake + thread_wakeup，
 * 绝不持 CP 锁调用 HFI。周期 20 ms，submit 唤醒可立刻打断睡眠实现零延迟升频。
 * 频率变化时同步 gCurFreqMhz，`gpu.freq_mhz` 因此暴露真实当前值；并累计
 * gDcvsSwitches / gDcvsErrs 遥测。连续失败达到阈值熔断并尝试恢复到 670 MHz。 */
constexpr UINT32 kDcvsTickMs = 20u;
volatile UINT32 gDcvsWorkerRun = 0u;

UINT64 DcvsNowNs()
{
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

BOOL ReadHwMonU32(const CHAR8 *path, UINT32 *out)
{
    if (!out) return FALSE;
    UINT64 v = 0u;
    if (!hw_mon_read_u64_force(path, &v)) return FALSE;
    if (v > 0xffffffffull) v = 0xffffffffull;
    *out = (UINT32)v;
    return TRUE;
}

VOID DcvsTick(dcvs::State *st)
{
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    if (!dev) return;

    dcvs::Inputs in{};
    in.now_ns = DcvsNowNs();
    in.last_submit_ns = __atomic_load_n(&dcvs::gLastSubmitNs, __ATOMIC_ACQUIRE);

    /* 在途任务：CP 未就绪/中毒时读不到进度，保守按"有任务"处理保持顶档。 */
    UINT32 issued = 0u, retired = 0u;
    GpuCp *cp = dev->Cp();
    const BOOL have_progress = (cp != nullptr) && cp->FenceProgress(&issued, &retired);
    in.work_pending = have_progress ? (issued != retired) : TRUE;

    UINT32 active = 0u;
    if (ReadHwMonU32("touch.active", &active)) in.touch_active = (active != 0u);
    UINT32 last_ms = 0u;
    if (ReadHwMonU32("touch.last_active_ms", &last_ms)) in.touch_last_active_ms = last_ms;

    UINT32 cap = 0u;
    if (ReadHwMonU32("perf.cap.gpu_mhz", &cap)) in.perf_cap_mhz = cap;
    UINT32 gpu_mc = 0u;
    if (ReadHwMonU32("sensor.tsens.gpu", &gpu_mc)) in.tsens_gpu_mc = gpu_mc;

    const UINT32 target = dcvs::Step(st, in);
    const UINT32 top = dcvs::AllowedTop(*st, in.perf_cap_mhz);
    __atomic_store_n(&dcvs::gDcvsTopPerf, top, __ATOMIC_RELEASE);

    if (target == st->perf_index) return;
    const UINT32 prev = st->perf_index;
    const Result r = dev->SetGpuPerfIndex(target);
    if (r == Result::Ok) {
        dcvs::OnSwitchOk(st, target);
        __atomic_store_n(&dcvs::gCurPerfIndex, target, __ATOMIC_RELEASE);
        __atomic_store_n(&dcvs::gCurFreqMhz, dcvs::OppMhz(target), __ATOMIC_RELEASE);
        __atomic_add_fetch(&dcvs::gDcvsSwitches, 1ull, __ATOMIC_RELAXED);
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "dcvs: perf %u -> %u (%u MHz)\n",
                  prev, target, dcvs::OppMhz(target));
        return;
    }

    __atomic_add_fetch(&dcvs::gDcvsErrs, 1ull, __ATOMIC_RELAXED);
    const BOOL fused = dcvs::OnSwitchError(st);
    LOG_ERROR(TAG_GPU, GPU_PUBLISH,
              "dcvs: switch perf=%u failed: %s (streak=%u/%u)\n",
              target, ResultName(r), st->err_streak, st->fuse_threshold);
    if (!fused) return;

    __atomic_store_n(&dcvs::gDcvsFused, 1u, __ATOMIC_RELEASE);
    LOG_ERROR(TAG_GPU, GPU_PUBLISH,
              "dcvs: consecutive failures exceeded threshold; fusing to fixed 670 MHz\n");
    const UINT32 actual = __atomic_load_n(&dcvs::gCurPerfIndex, __ATOMIC_RELAXED);
    if (actual != dcvs::kTopPerf) {
        const Result rr = dev->SetGpuPerfIndex(dcvs::kTopPerf);
        if (rr == Result::Ok) {
            dcvs::OnSwitchOk(st, dcvs::kTopPerf);
            __atomic_store_n(&dcvs::gCurPerfIndex, dcvs::kTopPerf, __ATOMIC_RELEASE);
            __atomic_store_n(&dcvs::gCurFreqMhz, dcvs::OppMhz(dcvs::kTopPerf), __ATOMIC_RELEASE);
            __atomic_add_fetch(&dcvs::gDcvsSwitches, 1ull, __ATOMIC_RELAXED);
            LOG_INFO(TAG_GPU, GPU_PUBLISH, "dcvs: restored 670 MHz and stopped\n");
        } else {
            __atomic_add_fetch(&dcvs::gDcvsErrs, 1ull, __ATOMIC_RELAXED);
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                      "dcvs: restore 670 MHz failed: %s; staying at last good perf=%u\n",
                      ResultName(rr), actual);
        }
    }
    __atomic_store_n(&gDcvsWorkerRun, 0u, __ATOMIC_RELEASE);
}

VOID GpuDcvsThread(VOID *, wait_result_t)
{
    dcvs::State st{};
    st.perf_index = dcvs::ClampPerf(
        __atomic_load_n(&dcvs::gCurPerfIndex, __ATOMIC_ACQUIRE));
    while (__atomic_load_n(&gDcvsWorkerRun, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&dcvs::gDcvsWake, 0u, __ATOMIC_RELEASE);
        DcvsTick(&st);
        if (__atomic_load_n(&gDcvsWorkerRun, __ATOMIC_ACQUIRE) == 0u) break;
        assert_wait_timeout((event_t)(UINTPTR)&dcvs::gDcvsEvent, THREAD_UNINT,
                            kDcvsTickMs, NSEC_PER_MSEC);
        if (__atomic_load_n(&dcvs::gDcvsWake, __ATOMIC_ACQUIRE) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            continue;
        }
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

/* boot-arg `dagu-gpu-dcvs` 默认 0：显式 =1 才启用（单变量开关，便于回归）。 */
VOID StartDcvsWorker()
{
    INT32 on = 0;
    if (!PE_parse_boot_argn("dagu-gpu-dcvs", &on, sizeof(on)) || on != 1) {
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "dcvs: disabled (dagu-gpu-dcvs=%d, default 0)\n", on);
        return;
    }
    if (__atomic_exchange_n(&gDcvsWorkerRun, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(GpuDcvsThread, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gDcvsWorkerRun, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "dcvs: worker refused rc=%d\n", (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_INFO(TAG_GPU, GPU_PUBLISH,
             "dcvs: worker started (idle=%llu ms, tick=%u ms, OPP 305/400/442/490/525/587/670 MHz)\n",
             (unsigned long long)(dcvs::kIdleTimerNs / 1000000ull), kDcvsTickMs);
}

} // namespace

/* 提交登记：把"这一笔写了哪些 BO 的哪些页"记进退休环。
 * 调用点：SubmitCore 成功拿到 out.fence 之后（**在** gArena 的锁之外）。 */
VOID RecordSubmittedJob(UINT32 fence, const VOID *owner, BOOL manifest_complete,
                        const ScopedAccess *accesses, UINT32 access_count)
{
    if (!fence || !owner) return;   /* fence 0 = 没签出去；owner 0 = 内核内部缓冲 */

    /* 先把"这一笔会不会退化"算清楚：写条目计数在锁外做，避免占着锁扫 40 条。 */
    BOOL full = FALSE;
    UINT32 writes = 0;
    if (!manifest_complete || !accesses || !access_count) {
        full = TRUE;
    } else {
        for (UINT32 i = 0; i < access_count; ++i) {
            if (!(accesses[i].access & 2u)) continue;
            if (++writes > kRetireWritesMax) { full = TRUE; break; }
        }
        if (full) writes = 0;
    }

    RetireLockAcquire();
    if (gRetireCount < kRetireRingCap) {
        PendingRetireJob &j = gRetireRing[(gRetireHead + gRetireCount) % kRetireRingCap];
        j.valid        = TRUE;
        j.fence        = fence;
        j.owner        = owner;
        j.full_acquire = full;
        j.write_count  = 0;
        if (!full) {
            UINT32 k = 0;
            for (UINT32 i = 0; i < access_count && k < writes; ++i) {
                if (!(accesses[i].access & 2u)) continue;
                j.writes[k++] = accesses[i];
            }
            j.write_count = k;
        }
        ++gRetireCount;
        RetireLockRelease();
        return;
    }
    RetireLockRelease();

    /* 环满：先**同步推进一次退休**腾槽（这是正常路径：GPU 稍微落后一点就能腾出）。 */
    RetireCompletedJobs();

    RetireLockAcquire();
    if (gRetireCount < kRetireRingCap) {
        PendingRetireJob &j = gRetireRing[(gRetireHead + gRetireCount) % kRetireRingCap];
        j.valid        = TRUE;
        j.fence        = fence;
        j.owner        = owner;
        j.full_acquire = full;
        j.write_count  = 0;
        if (!full) {
            UINT32 k = 0;
            for (UINT32 i = 0; i < access_count && k < writes; ++i) {
                if (!(accesses[i].access & 2u)) continue;
                j.writes[k++] = accesses[i];
            }
            j.write_count = k;
        }
        ++gRetireCount;
        RetireLockRelease();
        return;
    }
    /* 推进之后仍然满（128 笔在途 ⇒ CP 已经落后一秒以上）：这一笔降级为全量补偿。
     * 精确写集合丢掉，但退休到它的 fence 时会做一次全量 acquire（超集 ⇒ 正确）。 */
    AddCompensationLocked(owner, fence);
    RetireLockRelease();
}

/* 退休：把 `fence <= hw_retired` 的作业逐个做 scoped cache 维护。
 *
 * 这是 v116 的核心去重点。三个调用点（SubmitCore 登记前腾槽 / WaitFence 等完 /
 * 退休线程被中断唤醒）都走它，而它在"已经追平"时只做一次整数比较就返回。 */
VOID RetireCompletedJobs()
{
    GpuDevice *dev = __atomic_load_n(&gDevice, __ATOMIC_ACQUIRE);
    GpuCp *cp = dev ? dev->Cp() : nullptr;
    UINT32 issued = 0;
    UINT32 hw = 0;
    const BOOL have = (cp != nullptr) && cp->FenceProgress(&issued, &hw);
    const bool poisoned = (cp != nullptr) && cp->IsPoisoned();
    if (have) {
        /* v118：WaitFence / 退休线程 / 提交前腾槽**三条路都经过这里**，把"硬件真的
         * 退到哪"同步给显示 watch —— ISR 万一读到的是旧水位没投递，这里补上。 */
        irq::NoteRetiredFence(hw);
    } else if (poisoned) {
        /* CP 熔断后 fence 永远不会 retire：已经 armed 的 watch 必须强唤醒，否则
         * 显示端会一直死等到自己的 2 ms 定时器（那是最后一道兜底，不是第一道）。 */
        irq::ForceDisplayFenceWatch();
    }
    if (!have) {
        /* 给不出可信进度（未就绪 / 已中毒 / memptrs 没分配）：**绝不推进水位**，
         * 只把当前快照发布出去 —— 用户态因此能看到"卡在哪一个 fence"。 */
        RetireLockAcquire();
        const UINT32 sw = gSoftwareRetired;
        PublishSharedStatusLocked(issued, sw, TRUE);
        RetireLockRelease();
        return;
    }

    RetireLockAcquire();
    /* ---- 快路径：0 µs ----
     * 3~4 次 WaitFence 里只有第一次真的需要做事；后面几次 hw 没前进、或者退休线程
     * 已经把它做完了，这里一次比较就返回（v115b 每次都要全量刷一遍）。 */
    if (!RetireTargetAdvanced(gSoftwareRetired, hw)) {
        const UINT32 sw = gSoftwareRetired;
        PublishSharedStatusLocked(issued, sw, poisoned);
        RetireLockRelease();
        return;
    }
    /* ---- 单线程串行 ----
     * 4 个 WaitFence 线程同时醒来时只让一个真的做；其余在这个事件上等它做完，
     * 然后回到上面的快路径 0 µs 返回。没有这一步，4 个线程会对同一批 fence 各刷一遍
     * —— 正是 v115b 2.63 s 的复现条件。 */
    while (gRetireInFlight) {
        /* 锁没建起来（IOLockAlloc 失败，已经 ERROR 过一次）⇒ 退化成并发做：
         * 重复刷 cache 只是慢，不会错（每次刷都是幂等的 clean+invalidate）。 */
        if (!gRetireLock) break;
        IOLockSleep(gRetireLock, (void *)&gRetireInFlight, THREAD_UNINT);
    }
    gRetireInFlight = TRUE;
    /* 变成领导线程之后**立刻重读一次水位**：等锁的这一段时间里，退休线程或前一个
     * 领导线程可能已经把它的 target 处理完了。不重读会用过时的 target 白跑一轮，
     * 更糟的是收尾时可能把已经推进的水位往回拨。 */
    {
        UINT32 i3 = 0, r3 = 0;
        if (cp->FenceProgress(&i3, &r3)) {
            issued = i3;
            hw = r3;
        }
    }
    if (!RetireTargetAdvanced(gSoftwareRetired, hw)) {
        const UINT32 sw = gSoftwareRetired;
        gRetireInFlight = FALSE;
        PublishSharedStatusLocked(issued, sw, poisoned);
        IOLockWakeup(gRetireLock, (void *)&gRetireInFlight, false);
        RetireLockRelease();
        return;
    }

    UINT32 target = hw;
    for (;;) {
        BOOL consumed   = FALSE;
        BOOL have_job   = FALSE;
        BOOL full       = FALSE;
        const VOID *owner = nullptr;
        UINT32 wcount   = 0;
        const VOID *comp_owner = nullptr;
        BOOL have_comp  = FALSE;
        /* 一次只摘一笔作业：ScopedAccess[16] = 512 B 是这条路径的**全部**栈开销
         * （8 笔一起拷会是 4.3 KiB，足够把 16 KiB 内核栈顶掉三分之一）。 */
        ScopedAccess writes[kRetireWritesMax];

        /* 顺手重读一次水位：这一轮里 GPU 可能又完成了几笔，省掉后面的轮次。 */
        UINT32 i2 = 0, r2 = 0;
        if (cp->FenceProgress(&i2, &r2) && (INT32)(r2 - target) > 0) {
            issued = i2;
            target = r2;
        }

        if (gRetireCount) {
            const PendingRetireJob &j = gRetireRing[gRetireHead];
            if ((INT32)(target - j.fence) >= 0) {
                consumed = TRUE;
                have_job = j.valid;
                owner    = j.owner;
                full     = j.full_acquire;
                wcount   = j.write_count > kRetireWritesMax ? kRetireWritesMax : j.write_count;
                if (have_job && !full && wcount) {
                    for (UINT32 k = 0; k < wcount; ++k) writes[k] = j.writes[k];
                }
                /* 出环。**作废的作业也必须出环**，否则它会卡住水位（CancelOwnerRetireJobs
                 * 只是把 valid 清掉，不能从环中间摘）。 */
                gRetireRing[gRetireHead].valid = FALSE;
                gRetireHead = (gRetireHead + 1u) % kRetireRingCap;
                --gRetireCount;
            }
        }
        if (!consumed) {
            /* 环里已经没有可退休的作业：先看降级补偿表，再决定推进水位。 */
            for (UINT32 i = 0; i < kRetireCompCap; ++i) {
                if (!gRetireComp[i].valid) continue;
                if ((INT32)(target - gRetireComp[i].fence) < 0) continue;
                comp_owner = gRetireComp[i].owner;
                gRetireComp[i].valid = FALSE;
                have_comp = TRUE;
                break;
            }
            if (!have_comp) {
                /* 所有 fence <= target 的作业都处理完了（环里剩下的 fence 都 > target，
                 * 降级表也没有到期项）⇒ 水位推进到 target。
                 * **单调**：任何情况下都不允许把水位往回拨（并发的 follower 可能带着
                 * 一个更早读到的 target 走到这里，回拨会让已经刷过的 fence 再被"未完成"）。 */
                gSoftwareRetired = RetireWatermarkNext(gSoftwareRetired, target);
                break;
            }
        }
        RetireLockRelease();
        /* ---- 锁外做真正的 cache 维护（可能阻塞、可能抢占、可能刷几万页） ---- */
        if (consumed) {
            if (have_job) {
                if (full) {
                    /* 非 manifest 提交：退回 v115b 的全量路径（正确性优先）。 */
                    gArena.AcquireImportedWritesFor(owner);
                } else if (wcount) {
                    /* 只刷这一笔真的写过的页 —— v116 省下来的主要部分。 */
                    gArena.AcquireImportedScoped(owner, writes, wcount, TRUE);
                }
                /* wcount == 0：这一笔没有任何 GPU 写（纯读提交）⇒ 0 维护，什么都不做。 */
            }
            /* have_job == FALSE（owner 已关闭 / 被作废）：什么都不用做。 */
        } else {
            gArena.AcquireImportedWritesFor(comp_owner);   /* 降级：全量超集 */
        }
        RetireLockAcquire();
        ++gRetireJobs;
    }
    gRetireInFlight = FALSE;
    PublishSharedStatusLocked(issued, gSoftwareRetired, poisoned);
    /* 唤醒等待者（follower 与退休线程共用这个条件变量；广播是安全的）。 */
    IOLockWakeup(gRetireLock, (void *)&gRetireInFlight, false);
    RetireLockRelease();
}

/* 关连接**之前**调：把这个 owner 名下还没退休的作业全部作废并清掉降级补偿项。
 *
 * 为什么不能省：`owner` 是 AGXDeviceUserClient*，对象 free 之后环里那条记录就是一个
 * 悬空指针。虽然退休路径只做**指针比较**（不解引用，所以不会 UAF），但地址被新连接
 * 复用时会拿别人的写集合去刷别人的 BO —— 刷是安全的，只是白干活且日志会骗人。
 * 顺手推进一次退休，让"这个连接最后的几笔"有机会正常做完。 */
VOID CancelOwnerRetireJobs(const VOID *owner)
{
    if (!owner) return;
    RetireLockAcquire();
    for (UINT32 i = 0; i < kRetireRingCap; ++i) {
        if (gRetireRing[i].valid && gRetireRing[i].owner == owner) {
            gRetireRing[i].valid = FALSE;
            gRetireRing[i].write_count = 0;
        }
    }
    for (UINT32 i = 0; i < kRetireCompCap; ++i) {
        if (gRetireComp[i].valid && gRetireComp[i].owner == owner) gRetireComp[i].valid = FALSE;
    }
    RetireLockRelease();
    /* 环外推进一次：GPU 已经完成的那些笔现在就该刷（否则这个连接关完以后，
     * 那些 fence 永远不会再有人来退休）。 */
    RetireCompletedJobs();
    LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "v116: retire jobs cancelled for owner=%p\n", owner);
}

/* 遥测读源（dagu_gpu_get_v116_stats 用）。 */
VOID RetireQueueStats(UINT64 *retire_jobs, UINT64 *status_pub, UINT32 *pending,
                      UINT32 *software_retired, UINT32 *degraded)
{
    RetireLockAcquire();
    const UINT64 jobs = gRetireJobs;
    const UINT64 pubs = gStatusPub;
    const UINT32 pend = gRetireCount;
    const UINT32 sw   = gSoftwareRetired;
    RetireLockRelease();
    if (retire_jobs) *retire_jobs = jobs;
    if (status_pub) *status_pub = pubs;
    if (pending) *pending = pend;
    if (software_retired) *software_retired = sw;
    if (degraded) *degraded = __atomic_load_n(&gRetireDegraded, __ATOMIC_RELAXED);
}

/* 特性位（`dagu_gpu_get_v116_stats` 的 flags）：
 *   bit0 status_page_on, bit1 manifest_on, bit2 manifest_seed_on。 */
UINT32 V116FeatureFlags()
{
    return (gStatusPageOn ? 1u : 0u) | (gManifestOn ? 2u : 0u) | (gManifestSeedOn ? 4u : 0u);
}

/* `clientMemoryForType` 的 4 KiB 只读状态页入口（`abi::kStatusPageType` = 'STAT'）。
 * 成功时**已经** retain 过一次，引用交给 IOKit 消费（与 mailbox 那条路径同一套规矩）。 */
BOOL StatusPageDescriptor(IOMemoryDescriptor **md, IOOptionBits *options)
{
    if (!md) return FALSE;
    *md = nullptr;
    if (!gStatusPageOn || !gStatusPage || !gStatusLine) return FALSE;
    gStatusPage->retain();
    *md = gStatusPage;
    /* 只读 + anywhere：状态页是内核单方面写的，用户态拿到的绝不能是可写映射
     * （否则用户态可以伪造"某个 fence 已完成"，显示端会拿去换帧）。 */
    if (options) *options = (IOOptionBits)(kIOMapAnywhere | kIOMapReadOnly);
    return TRUE;
}

/* 官方声明见 bsd/sys/proc.h:281 `void proc_name(int pid, char *buf, int size)`。
 * 这里逐字照抄：一旦某个 XNU 头把 bsd/sys/proc.h 拉进来，`void *buf` 的旧写法
 * 会与它冲突（同名 extern "C" 函数不能只靠参数类型重载）。 */
extern "C" void proc_name(int pid, char *buf, int size);

/* 多客户端插件槽位表。GAP-22 Phase 2：**13 槽切窗已彻底拆除**。
 *
 * 旧模型是"单 CB0/TTBR0 + 驱动侧划窗"：整个 32 位 GPU VA 只有 2048 MiB 的插件窗，
 * 13 个连接按 512 MiB / 128 MiB 切开，第 14 个连接只能被拒（kIOReturnBusy）。
 * 现在每个连接有自己的 SMMU 地址空间（A650Smmu::CreateVm），于是：
 *   - 每个连接都能用**完整 2 GiB**（kClientVaStart=0x80000000、kClientVaSize=2 GiB，
 *     即页表 L1[2]/L1[3]），连接之间在页表层面隔离，同一 VA 互不冲突；
 *   - 并发上限从 13 提到 64（= A650Smmu::kMaxProcVms）；
 *   - 槽位退化成纯记账（pid/comm/VA 峰值），不再决定地址；
 *   - 不再有 backboardd 专属槽位。 */
namespace {

/* 编译期守卫（替代已删除的 13 槽表）：每连接窗口必须是 2 MiB 对齐、非零、且整体
 * 落在用户 L1[2..3]（0x80000000..0x1_0000_0000）之内。这三条一改就在编译期断掉。 */
static_assert((kClientVaStart & 0x1fffffull) == 0ull,
              "per-client VA window must be 2 MiB aligned");
static_assert(kClientVaSize == (2ull << 30),
              "each client gets the full 2 GiB user window (L1[2..3])");
static_assert(kClientVaStart == 0x80000000ull,
              "per-client window starts at 0x80000000: below that is the shared kernel subtree L1[1]");
static_assert(kClientVaStart + kClientVaSize <= 0x100000000ull,
              "the whole per-client window must stay inside the 32-bit GPU VA space");

/* 占槽者与 VA 高水位诊断：受 gPluginSlotLock 保护，**零动态内存、零静态构造**
 * （POD 数组零初始化，不产生 __GLOBAL__sub_I_*）。只服务于真机取证，不参与任何行为判定：
 * 谁拿着槽（pid/comm）+ 该槽映射过的 VA 峰值，用来一眼区分“真并发爆槽”和“槽位泄漏”。 */
struct PluginSlotDiag {
    INT32  pid;
    CHAR8  comm[20];
    UINT64 va_peak_bytes;
};
bool gPluginSlotInUse[kMaxPluginClients]{};
PluginSlotDiag gPluginSlotDiag[kMaxPluginClients]{};
IOLock *gPluginSlotLock = nullptr;

IOLock *PluginSlotLock()
{
    if (IOLock *made = __atomic_load_n(&gPluginSlotLock, __ATOMIC_ACQUIRE)) return made;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gPluginSlotLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

/* 安全截断拷贝：不信任入参的终止符（proc_name 可能正好填满缓冲区），
 * 最多写 cap-1 个字符并补 '\0'。 */
void CopyPluginComm(CHAR8 *dst, UINT32 cap, const CHAR8 *src)
{
    if (!dst || !cap) return;
    UINT32 n = 0;
    if (src) {
        while ((n + 1) < cap && src[n] != '\0') {
            dst[n] = src[n];
            ++n;
        }
    }
    dst[n] = '\0';
}

/* 爆槽诊断（MakeUserClient 拒绝 open 时调用）：**锁内**快照全部槽位的占用状态，
 * **锁外**逐行打印占槽者。每行固定格式、长度可控（≤ ~70 字符），只在错误路径出现
 * （64 槽全忙时最多 64 行，正常启动不会走到这里）。 */
void LogPluginSlotHolders(void)
{
    bool inUse[kMaxPluginClients]{};
    PluginSlotDiag diag[kMaxPluginClients]{};
    IOLock *const lock = PluginSlotLock();
    if (lock) IOLockLock(lock);
    UINT32 used = 0;
    for (UINT32 i = 0; i < kMaxPluginClients; ++i) {
        inUse[i] = gPluginSlotInUse[i];
        diag[i] = gPluginSlotDiag[i];
        if (inUse[i]) ++used;
    }
    if (lock) IOLockUnlock(lock);
    /* GAP-22 Phase 2：没有 backboardd 专属槽了，64 个槽位完全对等。
     * 这里列出全部持有者，用来区分"真 64 并发"与"槽位泄漏（pid 早死了还挂着）"。 */
    LOG_ERROR(TAG_GPU, GPU_PUBLISH,
              "plugin slot holders: %u/%u in use\n",
              used, kMaxPluginClients);
    for (UINT32 i = 0; i < kMaxPluginClients; ++i) {
        if (!inUse[i]) continue;
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                  "  holder[%u]: pid=%d comm=%s va_peak=%lluMiB (%lluB)\n", i, diag[i].pid,
                  diag[i].comm[0] ? diag[i].comm : "-",
                  (unsigned long long)((diag[i].va_peak_bytes + ((1ull << 20) - 1u)) >> 20),
                  (unsigned long long)diag[i].va_peak_bytes);
    }
}
} // namespace

bool PluginSlotAcquire(const CHAR8 *comm, UINT32 *outSlot, UINT64 *outVaStart, UINT64 *outVaSize,
                       INT32 pid)
{
    if (!outSlot || !outVaStart || !outVaSize) return false;
    IOLock *const lock = PluginSlotLock();
    if (lock) IOLockLock(lock);
    UINT32 chosen = kNoPluginSlot;
    /* 纯并发槽位分配（GAP-22 Phase 2）：64 个槽位无差别，谁先来谁先拿。
     * 不再按 comm 挑槽（旧模型的 backboardd 专属槽是"划窗"时代的产物）。 */
    for (UINT32 i = 0; i < kMaxPluginClients; ++i) {
        if (!gPluginSlotInUse[i]) {
            chosen = i;
            break;
        }
    }
    if (chosen != kNoPluginSlot) {
        gPluginSlotInUse[chosen] = true;
        PluginSlotDiag &diag = gPluginSlotDiag[chosen];
        diag.pid = pid;
        CopyPluginComm(diag.comm, (UINT32)sizeof(diag.comm), comm);
        diag.va_peak_bytes = 0;
        *outSlot = chosen;
        /* 每个连接独享完整 2 GiB（GAP-22 Phase 2：页表按 VM 隔离，不再划窗）。 */
        *outVaStart = kClientVaStart;
        *outVaSize = kClientVaSize;
    }
    if (lock) IOLockUnlock(lock);
    return chosen != kNoPluginSlot;
}

void PluginSlotRelease(UINT32 slot)
{
    if (slot >= kMaxPluginClients) return;
    PluginSlotDiag snap{};
    bool held = false;
    IOLock *const lock = PluginSlotLock();
    if (lock) IOLockLock(lock);
    if (gPluginSlotInUse[slot]) {
        snap = gPluginSlotDiag[slot];        /* 锁内快照，锁外打印（日志不能持锁） */
        gPluginSlotInUse[slot] = false;
        gPluginSlotDiag[slot] = PluginSlotDiag{};
        held = true;
    }
    if (lock) IOLockUnlock(lock);
    if (!held) return;
    /* VA 峰值 >= 32 MiB 的槽位才值得进 INFO（真机默认只开 INFO），小槽留 DEBUG。 */
    const UINT64 peakMib = (snap.va_peak_bytes + ((1ull << 20) - 1u)) >> 20;
    if (snap.va_peak_bytes >= (32ull << 20)) {
        LOG_INFO(TAG_GPU, GPU_PUBLISH,
                 "slot=%u pid=%d comm=%s released va_peak=%lluMiB (%lluB)\n", slot, snap.pid,
                 snap.comm[0] ? snap.comm : "-", (unsigned long long)peakMib,
                 (unsigned long long)snap.va_peak_bytes);
    } else {
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
                  "slot=%u pid=%d comm=%s released va_peak=%lluMiB (%lluB)\n", slot, snap.pid,
                  snap.comm[0] ? snap.comm : "-", (unsigned long long)peakMib,
                  (unsigned long long)snap.va_peak_bytes);
    }
}

void PluginSlotNoteVaPeak(UINT32 slot, UINT64 peakBytes)
{
    if (slot >= kMaxPluginClients) return;
    IOLock *const lock = PluginSlotLock();
    if (lock) IOLockLock(lock);
    /* 只在槽位仍被持有时记账：槽已释放说明上报方是迟到的旧客户端，不能污染下一个持有者
     * （Acquire 也会把 va_peak_bytes 归零，这里再加一道保护）。 */
    if (gPluginSlotInUse[slot] && peakBytes > gPluginSlotDiag[slot].va_peak_bytes) {
        gPluginSlotDiag[slot].va_peak_bytes = peakBytes;
    }
    if (lock) IOLockUnlock(lock);
}

class A650AcceleratorService final : public IOService {
    OSDeclareDefaultStructors(A650AcceleratorService)
public:
    /* 统计"谁在探测我们"：Metal 发现流程是 IOServiceMatching("IOAcceleratorES")
     * → 读 MetalPluginName → 加载对应 bundle。这里只计数与打日志，不改变行为。 */
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
    /* 第 1 步：先拒绝打开并把原因说清楚；第 2 步接 AGXDeviceUserClient + 16 方法。 */
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(A650AcceleratorService, IOService)

/* 探测计数：同一把钥匙被读一次就记一次，并打日志（真机上就是"系统来看了我们"的证据）。 */
static UINT32 gPropertyReads = 0;
static void NotePropertyRead(const char *key)
{
    if (!key) return;
    const UINT32 n = ++gPropertyReads;
    if (n <= 8 || (n % 256) == 0) {
        LOG_VERBOSE(TAG_GPU, GPU_PROBE, "registry property read[%u]: %s\n", n, key);
    }
}

OSObject *A650AcceleratorService::copyProperty(const OSSymbol *key) const
{
    NotePropertyRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *A650AcceleratorService::copyProperty(const OSString *key) const
{
    NotePropertyRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *A650AcceleratorService::copyProperty(const char *key) const
{
    NotePropertyRead(key);
    return IORegistryEntry::copyProperty(key);
}

#define super IOService
/* user client 创建逻辑提成自由函数：普通服务与 AGXAccelerator（真 IOAcceleratorES 子类）
 * 共用同一份，避免两处实现漂移。 */
static IOReturn MakeUserClient(IOService *provider, task_t owningTask, void *securityID,
                               UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;

    /* 关键：在**创建之前**留痕。
     * IOUserClient.cpp:4515 的 mac_iokit_check_open 在 newUserClient 之后执行，被拒时我们
     * 仍能看到这一条；而 :4356 的 mac_iokit_check_open_service 在 newUserClient 之前返回，
     * 驱动侧永远看不到——那种情况只能靠 dmesg 的 "deny(1) iokit-open-service" 区分。 */
    const int attemptPid = task_pid(owningTask);
    OpenRecord *attemptRec = OpenRecordFor(attemptPid, true);
    (void)attemptRec;   /* 仅用于 ATTEMPT 日志，DEBUG 被编译掉时避免 unused */
    /* 计数器在宏外自增：LOG_VERBOSE/DEBUG 在 Release 下会被编译掉，不能被副作用依赖。 */
    const UINT32 attemptNo = ++gOpenAttempts;
    (void)attemptNo;
    LOG_DEBUG(TAG_GPU, GPU_LIFE, "ATTEMPT#%u pid=%d type=0x%x provider=%s pidOpensSoFar=%u\n",
        attemptNo, attemptPid, type,
        (provider && provider->getName()) ? provider->getName() : "-",
        attemptRec ? attemptRec->opens : 0u);

    /* 只接受"我们自己的插件"这一种 open type。
     *
     * 依据（2026-12-04 `turnip-abi` 专家报告，全部带行号）：
     *  - Turnip 走 `IOAcceleratorES` + type **0x4147**（tu_knl_darwin.cc:261,263,272）；
     *  - **type 1 是系统原生 IOGPU 库**（NativeAdrenoPublish.cpp:1324-1326，真机记录
     *    alioth-bangbang0822.md:549,552,557）；
     *  - 参考实现对不认识的 type 一律拒绝（NativeAdrenoPublish.cpp:1326-1330），
     *    而我们原来对**任意** type 都建连接。
     *
     * 后果（真机实测 fl19/fl20/fl23/fl26）：系统 IOGPU 以 type=1 打开我们的服务，
     * 按它自己的 ABI 调 selector 2（structureInputSize=0 / structureOutputSize=536），
     * 我们按自家 BoAlloc（16 B 输入）校验 → BadArgument → 该任务 clientDied。
     * 那个 536 B 既不是我们的、也不是官方记录里的任何布局；支持它等于实现整套
     * IOGPUDeviceUserClient，不是当前目标。
     *
     * 所以：**只放行 kPluginOpenType(0x4147)**，其余一律拒绝并留痕。
     * 拒绝前把 type/pid 打出来，便于以后用 boot arg 做 A/B。 */
    /* 接受 **AGX 家族**，不是只接受 0x4147。
     *
     * 真机 fl31 记录：只放行 0x4147 时，有 **118 次**合法打开被拒，type 形如
     *   0x41477020 / 0x41477065 / 0x4147706e / 0x41477064 / 0x41477049 / 0x41477075 …
     * 也就是 `'AG' + 'p' + 一个字母` —— 这是**按属性名编码的探针**：系统（pid 29 等）每读一个
     * AGX 注册表属性就用一个新的 type 打开一次连接，日志里的 "GPU::probe registry property
     * read[N]" 走的就是它。这些不是原生 IOGPU，属于本服务的合法使用。
     *
     * 所以判据改为"高 16 位是否 'AG'(0x4147)"：兼容 0x4147 本身与全部 'AGp*'；
     * 只拒绝真正的异族 type —— 其中 type 1 是**系统原生 IOGPU**（`NativeAdrenoPublish.cpp:1324-1326`），
     * 它按自己的 ABI 调 selector 2（in=0/out=536），我们没实现、也不该实现。 */
    const bool agxFamily = (type == abi::kPluginOpenType) || ((type >> 16) == abi::kPluginOpenType);
    if (!agxFamily) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH,
            "refusing open type=0x%x pid=%d: not an 'AG' family open "
            "(native IOGPU uses type 1; its ABI is not implemented)\n",
            type, attemptPid);
        return kIOReturnUnsupported;
    }

    AGXDeviceUserClient *client = new AGXDeviceUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties) ||
        !client->attach(provider) || !client->start(provider)) {
        client->release();
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "user client attach/start failed (type=0x%x pid=%d)\n",
            type, attemptPid);
        return kIOReturnNoMemory;
    }
    if (type == abi::kPluginOpenType) {
        char comm[32]{};
        proc_name(attemptPid, comm, (int)sizeof(comm));
        UINT32 slot = kNoPluginSlot;
        UINT64 vaStart = 0, vaSize = 0;
        if (!PluginSlotAcquire(comm, &slot, &vaStart, &vaSize, attemptPid)) {
            client->release();
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                "refusing plugin client (pid=%d comm=%s): all %u slots busy\n",
                attemptPid, comm[0] ? comm : "-", kMaxPluginClients);
            /* 锁外快照：把每个占槽者（pid/comm/VA 峰值）打出来，真机上一眼区分
             * “13 个客户端真并发”还是“槽位泄漏（pid 早死了还挂着槽）”。 */
            LogPluginSlotHolders();
            return kIOReturnBusy;
        }
        /* GAP-22 Phase 2：为这个连接建一个**独立 SMMU 地址空间**（CB0 上的独立根表
         * + 独立 ASID，用户窗 0x80000000..0x1_0000_0000 完整 2 GiB）。
         * 失败必须立刻把槽位还回去并拒绝 open —— 没有页表的连接只会把每一笔 BoMap
         * 变成 BadArgument，不如在这里就失败（现场还能看到原因）。 */
        UINT32 vmId = kKernelVm;
        GpuDevice *const dev = gDevice;
        GpuSmmu *const smmu = dev ? dev->Smmu() : nullptr;
        const Result vmResult = smmu ? smmu->CreateVm(attemptPid, comm, &vmId)
                                     : Result::Unsupported;
        if (vmResult != Result::Ok) {
            PluginSlotRelease(slot);
            client->release();
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                "refusing plugin client (pid=%d comm=%s): smmu vm create failed (%s)\n",
                attemptPid, comm[0] ? comm : "-", ResultName(vmResult));
            return kIOReturnNoMemory;
        }
        client->setPluginSlot(slot, vaStart, vaSize, vmId);
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
            "=== IOServiceOpen: AGXDeviceUserClient (type=0x%x pid=%d comm=%s slot=%u "
            "vm=%u va=0x%llx+0x%llx) ===\n",
            type, attemptPid, comm[0] ? comm : "-", slot, vmId,
            (unsigned long long)vaStart, (unsigned long long)vaSize);
    } else {
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "=== IOServiceOpen: AGXDeviceUserClient (type=0x%x pid=%d) ===\n",
            type, attemptPid);
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn A650AcceleratorService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                               OSDictionary *properties, IOUserClient **handler)
{
    return MakeUserClient(this, owningTask, securityID, type, properties, handler);
}
#undef super

namespace { A650AcceleratorService *gService = nullptr;
IOService *gAgxService = nullptr;   /* 真正的 IOAcceleratorES 实例（Metal 发现目标） */ }
#else
/* host 构建没有 IOKit：用一个本地标志让同一份调用点也能编译/测试。 */
namespace { BOOL gHostPublished = false; }
#endif

BOOL AcceleratorPublished()
{
#ifdef DAGU_GPU_KERNEL
    return gService != nullptr;
#else
    return gHostPublished;
#endif
}

Result SelfTestSubmitPath()
{
#ifdef DAGU_GPU_KERNEL
    if (!gDevice || !gDevice->Cp() || !gArena.Ready()) return Result::Unsupported;

    /* 两个 BO：一个当 IB，一个当结果区。
     * IB 里必须放**合法的 PM4**——全 0 会被 CP 当 type-0 包，那是能把 GPU 挂死的
     * 形态。这里放已验证过的 CP_MEM_WRITE（0x3d，count=3），让 CP 把 magic 写进结果区。 */
    constexpr UINT32 kBoBytes = 0x1000;
    constexpr UINT32 kMagic   = 0xCAFEF00Du;
    constexpr UINT32 kCpMemWrite = 0x3du;

    UINT64 ib_handle = 0, out_handle = 0;
    UINT64 ib_va = 0, out_va = 0;
    Result r = gArena.AllocMapped(kBoBytes, &ib_handle, &ib_va);
    if (r != Result::Ok) { LOG_ERROR(TAG_GPU, GPU_SELFTEST, "submit: IB alloc %s\n", ResultName(r)); return r; }
    r = gArena.AllocMapped(kBoBytes, &out_handle, &out_va);
    if (r != Result::Ok) { (void)gArena.Free(ib_handle); return r; }

    void *ib_cpu = nullptr, *out_cpu = nullptr;
    BYTES sz = 0;
    if (gArena.Mapping(ib_handle, &ib_cpu, &sz) != Result::Ok ||
        gArena.Mapping(out_handle, &out_cpu, &sz) != Result::Ok || !ib_cpu || !out_cpu) {
        (void)gArena.Free(ib_handle); (void)gArena.Free(out_handle);
        LOG_ERROR(TAG_GPU, GPU_SELFTEST, "submit: BO CPU view unavailable\n");
        return Result::MemoryFailed;
    }

    auto *ib = static_cast<volatile UINT32 *>(ib_cpu);
    auto *res = static_cast<volatile UINT32 *>(out_cpu);
    res[0] = 0;
    res[1] = 0;
    (void)gArena.MaintainCache(out_handle);

    /* 第一段（诊断）：**把 CP_MEM_WRITE 直接放进 ring**，目标就是 arena 里的 BO。
     * 它单独验证"BO 的物理内存 + SMMU 映射 + 写入可见性"这条路——不涉及 IB 间接跳转。
     * 若这段过、后面 IB 段不过，就可以确定问题出在 CP_INDIRECT_BUFFER 而不是内存。 */
    {
        constexpr UINT32 kProbeMagic = 0x1BADB002u;
        /* CP_MEM_WRITE(0x3d, 3) 的头：count=3(popcount 偶→bit15)、opcode 0x3d(popcount 奇→bit23 不置) */
        constexpr UINT32 kMemWriteHdr = 0x70000000u | 3u | (1u << 15) | (0x3du << 16);
        const UINT32 direct[4] = {
            kMemWriteHdr,
            (UINT32)(out_va & 0xffffffffull),
            (UINT32)(out_va >> 32),
            kProbeMagic,
        };
        const Result dr = gDevice->Cp()->SubmitDirect(direct, 4);
        UINT32 seen = 0;
        if (dr == Result::Ok) {
            for (UINT32 i = 0; i < 1000; i++) {
                (void)gArena.MaintainCache(out_handle);
                seen = res[0];   /* 目标地址是 out_va+0；之前误读 res[1] 才误判失败 */
                if (seen == kProbeMagic) break;
#ifdef DAGU_GPU_KERNEL
                for (UINT32 s = 0; s < 20000u; s++) __asm__ __volatile__("yield" ::: "memory");
#endif
            }
        }
        LOG_DEBUG(TAG_GPU, GPU_SELFTEST,
            "submit: ring-direct CP_MEM_WRITE -> bo: %s bo_result=0x%x (want 0x%x)\n",
            ResultName(dr), seen, kProbeMagic);
        if (dr != Result::Ok || seen != kProbeMagic) {
            LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                "submit: BO memory path failed -> IB test skipped\n");
            (void)gArena.Free(ib_handle);
            (void)gArena.Free(out_handle);
            return dr != Result::Ok ? dr : Result::Timeout;
        }
    }
    /* PM4 type-7 头：count 在 bits[13:0]、奇校验 bit15、opcode 在 bits[22:16]、
     * 校验 bit23。这里按同一规则内联构造（与 cp/A650Cp.cpp 的 Pm4Type7 一致）。 */
    const UINT32 count = 3u, opcode = kCpMemWrite;
    UINT32 hdr = 0x70000000u | count | (opcode << 16);
    if ((__builtin_popcount(count) & 1) == 0) hdr |= (1u << 15);
    if ((__builtin_popcount(opcode) & 1) == 0) hdr |= (1u << 23);
    ib[0] = hdr;
    ib[1] = (UINT32)(out_va & 0xffffffffull);
    ib[2] = (UINT32)(out_va >> 32);
    ib[3] = kMagic;
    /* v110 起 AllocMapped(Contig) 经 getBytesNoCopy() 返回可缓存内核映射，而 GPU PTE
     * 为非缓存（writeback=0）：仅 dsb sy 不会把脏 cache 行刷回 DRAM，必须 dc civac。 */
    (void)gArena.MaintainCache(ib_handle);
    res[0] = 0;
    (void)gArena.MaintainCache(out_handle);

    /* **IB 长度必须是实际命令长度（4 dwords = 16 字节）**。
     * 传整个 BO（0x1000 = 1024 dwords）会让 CP 执行完 4 个有效词后读到全 0 →
     * 解成 type-0 包 → CP_OPCODE_ERROR（cp_int bit0）且不推进 rptr。
     * 这条已经在 "IB 长度" 上踩过一次，又被一次编辑覆盖回去，故在 SubmitIbs 里加日志。 */
    const UINT32 ib_bytes = 4 * 4;
    LOG_DEBUG(TAG_GPU, GPU_SELFTEST,
        "submit: IB words in memory = %08x %08x %08x %08x (bytes=%u)\n",
        (UINT32)ib[0], (UINT32)ib[1], (UINT32)ib[2], (UINT32)ib[3], ib_bytes);
    /* M5 契约：seq 传 0，让 SubmitIbs 在 RingLock 内原子分配（NextFenceSeq，与
     * gFenceSeq 同一个分配器）。旧代码在锁外 `++gFenceSeq` 先签号：包没进环（Busy /
     * 已中毒 / WPTR 写不出去）时这个号就永远不落地，而下面 WaitFenceTimeout(seq) 会
     * 去等一个从未进环的 fence（空号死等）。这里只认 SubmitIbs 回填的 done。 */
    UINT32 seq = 0;
    UINT32 done = 0;
    r = gDevice->Cp()->SubmitIbs(&ib_va, &ib_bytes, 1, 0u, &done);
    if (r == Result::Ok) seq = done;   /* 成功时 done == 本次真实入环的 seq */
    if (r == Result::Ok) {
        /* IB 真的被执行了吗？看结果区是否出现 magic。 */
        UINT32 seen = 0;
        for (UINT32 i = 0; i < 1000; i++) {
            (void)gArena.MaintainCache(out_handle);
            seen = res[0];
            if (seen == kMagic) break;
            /* 只等内存，不读 GPU 寄存器（总线挂死时读寄存器会卡死 CPU）。 */
            for (UINT32 spin = 0; spin < 20000u; spin++) {
                /* 纯延时：不读 GPU 寄存器，避免总线挂死时把 CPU 卡住。 */
                __asm__ __volatile__("yield" ::: "memory");
            }
        }
        LOG_DEBUG(TAG_GPU, GPU_SELFTEST,
            "submit: ib iova=0x%llx out iova=0x%llx fence=%u ib_result=0x%x\n",
            (unsigned long long)ib_va, (unsigned long long)out_va, seq, seen);
        if (seen != kMagic) r = Result::Timeout;
    } else {
        LOG_ERROR(TAG_GPU, GPU_SELFTEST, "submit: SubmitIbs %s\n", ResultName(r));
    }
    /* M5：async=1 时 SubmitIbs 只是"入环即返"，IB 和结果区 BO 必须等 GPU 真的用完才能退。
     * 释放后再让 CP 取指 = SMMU 翻译故障（还可能是不可恢复的 CP hang）。这里在 Free
     * 之前显式等一次 fence；等不到就**不释放**（宁可泄漏两页也不在 GPU 仍在访问时 unmap）。 */
    if (r == Result::Ok) {
        const Result wr = gDevice->Cp()->WaitFenceTimeout(seq, 2000000000ull);
        if (wr != Result::Ok) {
            LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                      "submit: fence %u did not retire in 2s (%s); keeping IB/out BO mapped\n",
                      seq, ResultName(wr));
            r = wr;
        }
    }
    if (r == Result::Ok) {
        (void)gArena.Free(ib_handle);
        (void)gArena.Free(out_handle);
    } else if (r != Result::Timeout) {
        /* Submit 本身失败：包没进环（或者进去了但 CP 已中毒），按原行为释放。 */
        (void)gArena.Free(ib_handle);
        (void)gArena.Free(out_handle);
    }
    /* 超时（IB 未执行 / fence 未 retire）时让两个 BO 留在 arena 里：自检已经失败，
     * 泄漏两页是为了不让 "GPU 还可能读" 的页被回收。 */
    if (r == Result::Ok) {
        LOG_INFO(TAG_GPU, GPU_SELFTEST,
            "=== IOKit submit path: BoAlloc -> IB execute -> WaitFence all Ok ===\n");
    }
    return r;
#else
    return Result::Unsupported;
#endif
}

/* GAP-22 Phase 2：真机开机隔离自检。
 *
 * 目的（"只耗 ~2 ms，却能在开机瞬间 100% 实锤"）：
 *   ① 两个进程 VM 各自的页表真的隔离 —— 同一个用户 VA 0x80000000 在两块页表里
 *      指向不同物理页，CP 的两次 CP_MEM_WRITE 互不串扰；
 *   ② 共享内核子树（L1[1]）真的生效 —— IB 放在内核 BO 窗（AllocMapped 的
 *      0x7xxxxxxx，属于 kernel_vm_ 的 L1[1]），两个进程的 CB0 页表都能取到它；
 *   ③ 跨 VM 的 CB0.TTBR0 实时切换（A650Cp::EnsureVmLocked → A650Smmu::ActivateVm）
 *      与 per-ASID TLBI 回收（DestroyVm 先 TLBIASID 再还表）零泄漏。
 *
 * 结构：两个 4 KiB "用户页"（AllocMapped 拿到内核 CPU 视图 + PA，再手动映进两个
 * 进程 VM 的同一个 VA），一个 4 KiB IB。任何一步失败都走 cleanup（逆序拆），
 * 失败也会把 live_vms 收回 0，不污染后续的用户连接。 */
Result SelfTestPerProcIsolation()
{
#ifdef DAGU_GPU_KERNEL
    if (!gDevice || !gDevice->Smmu() || !gDevice->Cp() || !gArena.Ready()) {
        return Result::Unsupported;
    }
    GpuSmmu *const smmu = gDevice->Smmu();
    GpuCp *const cp = gDevice->Cp();
    if (!smmu->IsSplitCb()) {
        LOG_INFO(TAG_GPU, GPU_SELFTEST,
                 "per-proc SMMU isolation self-test skipped: single CB0 (no per-proc page tables)\n");
        return Result::Unsupported;
    }

    constexpr UINT32 kPage = 0x1000u;
    constexpr UINT64 kSameVa = 0x80000000ull;      /* 两个 VM 刻意用同一个用户 VA */
    constexpr UINT32 kMagicA = 0x1111AAAAu;
    constexpr UINT32 kMagicB = 0x2222BBBBu;
    constexpr UINT32 kCpMemWrite = 0x3du;
    /* owner 用两个静态对象的地址：ReleaseAllFor 按连接实例比较，这里自造两个
     * "实例"即可（它们的生命周期覆盖整个自检）。 */
    static const UINT8 kOwnerAStorage = 0xA1u;
    static const UINT8 kOwnerBStorage = 0xB2u;
    const VOID *const ownerA = &kOwnerAStorage;
    const VOID *const ownerB = &kOwnerBStorage;

    Result r = Result::Ok;
    UINT32 vmA = kKernelVm, vmB = kKernelVm;
    UINT64 tokA = 0, tokB = 0, ibTok = 0;
    UINT64 vaA = 0, vaB = 0, ibIova = 0;
    void *cpuA = nullptr, *cpuB = nullptr, *cpuIb = nullptr;
    BYTES szA = 0, szB = 0, szIb = 0;
    UINT64 paA = 0, paB = 0;
    UINT32 magicA_seen = 0, magicB_seen = 0;
    INT32 stage = 0;   /* 记录已经走到哪一步，cleanup 只拆已经做出来的东西 */

    do {
        /* --- 1. 两个进程地址空间 --- */
        r = smmu->CreateVm(0, "selftest-A", &vmA);
        if (r != Result::Ok) { stage = 1; break; }
        r = smmu->CreateVm(0, "selftest-B", &vmB);
        if (r != Result::Ok) { stage = 2; break; }
        stage = 3;

        /* --- 2. 两块 4 KiB BO（内核 CPU 视图 + 物理页）--- */
        r = gArena.AllocMapped(kPage, &tokA, &vaA);
        if (r != Result::Ok) { stage = 4; break; }
        gArena.SetOwner(tokA, ownerA, 0);
        r = gArena.AllocMapped(kPage, &tokB, &vaB);
        if (r != Result::Ok) { stage = 5; break; }
        gArena.SetOwner(tokB, ownerB, 0);
        r = gArena.AllocMapped(kPage, &ibTok, &ibIova);
        if (r != Result::Ok) { stage = 6; break; }
        stage = 7;

        if (gArena.Mapping(tokA, &cpuA, &szA) != Result::Ok ||
            gArena.Mapping(tokB, &cpuB, &szB) != Result::Ok ||
            gArena.Mapping(ibTok, &cpuIb, &szIb) != Result::Ok ||
            !cpuA || !cpuB || !cpuIb || szA < kPage || szB < kPage || szIb < 16u ||
            gArena.PaOf(tokA, &paA, ownerA) != Result::Ok ||
            gArena.PaOf(tokB, &paB, ownerB) != Result::Ok) {
            r = Result::MemoryFailed;
            stage = 8;
            break;
        }

        /* --- 3. 两块物理页分别映进**两个不同 VM 的同一个 VA** --- */
        *(volatile UINT32 *)cpuA = 0;
        *(volatile UINT32 *)cpuB = 0;
        /* AllocMapped(Contig) 的 getBytesNoCopy() 是可缓存内核视图，而两份 VM 映射均为
         * 非缓存（writeback=0）：必须先 clean+invalidate，清掉 CPU 里的脏零行。 */
        (void)gArena.MaintainCache(tokA, ownerA);
        (void)gArena.MaintainCache(tokB, ownerB);
        r = smmu->MapUnprivAttrsVm(vmA, kSameVa, paA, kPage, 0u, 2u);
        if (r != Result::Ok) { stage = 9; break; }
        r = smmu->MapUnprivAttrsVm(vmB, kSameVa, paB, kPage, 0u, 2u);
        if (r != Result::Ok) { stage = 10; break; }
        stage = 11;

        /* --- 4. 两个小 IB：CP_MEM_WRITE(0x80000000, magic)，分别投到两个 VM ---
         * PM4 type-7 头：count 在 bits[13:0]、奇校验 bit15、opcode 在 bits[22:16]、
         * 校验 bit23（与 cp/A650Cp.cpp 的 Pm4Type7 同一规则内联构造）。 */
        {
            auto *ib = static_cast<UINT32 *>(cpuIb);
            const UINT32 count = 3u, opcode = kCpMemWrite;
            UINT32 hdr = 0x70000000u | count | (opcode << 16);
            if ((__builtin_popcount(count) & 1) == 0) hdr |= (1u << 15);
            if ((__builtin_popcount(opcode) & 1) == 0) hdr |= (1u << 23);
            const UINT32 ibBytes = 4u * 4u;
            const UINT64 *const ibIovaArg = &ibIova;

            ib[0] = hdr;
            ib[1] = (UINT32)(kSameVa & 0xffffffffull);
            ib[2] = (UINT32)(kSameVa >> 32);
            ib[3] = kMagicA;
            /* IB 在可缓存内核映射上写入、GPU 非缓存取指：不刷 cache 则 GPU 读到全 0 → CP_OPCODE_ERROR 挂死！ */
            (void)gArena.MaintainCache(ibTok);
            UINT32 seq = 0;
            r = cp->SubmitIbsVm(vmA, ibIovaArg, &ibBytes, 1u, 0u, &seq);
            if (r != Result::Ok) { stage = 12; break; }
            if (cp->WaitFenceTimeout(seq, 200000000ull) != Result::Ok) {
                cp->DumpTimeoutDiag();
                r = Result::Timeout;
                stage = 13;
                break;
            }
            stage = 14;

            ib[3] = kMagicB;
            (void)gArena.MaintainCache(ibTok);
            seq = 0;
            r = cp->SubmitIbsVm(vmB, ibIovaArg, &ibBytes, 1u, 0u, &seq);
            if (r != Result::Ok) { stage = 15; break; }
            if (cp->WaitFenceTimeout(seq, 200000000ull) != Result::Ok) {
                cp->DumpTimeoutDiag();
                r = Result::Timeout;
                stage = 16;
                break;
            }
            stage = 17;
        }

        /* --- 5. CPU 读回：A 的页只有 A 的魔数，B 的页只有 B 的魔数 --- */
        /* 先作废 CPU cache 行，避免读回阶段 3 留下的旧 0 而不是 GPU 刚写进 DRAM 的魔数。 */
        (void)gArena.MaintainCache(tokA, ownerA);
        (void)gArena.MaintainCache(tokB, ownerB);
        magicA_seen = *(volatile UINT32 *)cpuA;
        magicB_seen = *(volatile UINT32 *)cpuB;
        if (magicA_seen != kMagicA || magicB_seen != kMagicB) {
            LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                      "per-proc isolation FAILED: A=0x%x (want 0x%x) B=0x%x (want 0x%x) "
                      "same_va=0x%llx paA=0x%llx paB=0x%llx\n",
                      magicA_seen, kMagicA, magicB_seen, kMagicB,
                      (unsigned long long)kSameVa,
                      (unsigned long long)paA, (unsigned long long)paB);
            r = Result::Fault;
            stage = 18;
            break;
        }
        stage = 19;
    } while (0);

    /* --- cleanup：逆序拆（BO → 切离 VM → 销毁 VM）。**永远**执行。 --- */
    /* 先摘掉 0x80000000 的用户映射：接着就要把这两块 BO 的物理页还给系统，不能让
     * 进程页表里还留着指向它们的有效叶子（哪怕只差几微秒，也是页表级 UAF）。 */
    if (vmA >= kFirstProcVm) smmu->UnmapVm(vmA, kSameVa, kPage);
    if (vmB >= kFirstProcVm) smmu->UnmapVm(vmB, kSameVa, kPage);
    if (stage >= 4 && tokA) (void)gArena.ReleaseAllFor(ownerA, 0);
    if (stage >= 5 && tokB) (void)gArena.ReleaseAllFor(ownerB, 0);
    if (stage >= 6 && ibTok) (void)gArena.Free(ibTok);
    if (vmA >= kFirstProcVm) {
        cp->QuiesceAndDetachVm(vmA);
        smmu->DestroyVm(vmA);
    }
    if (vmB >= kFirstProcVm) {
        cp->QuiesceAndDetachVm(vmB);
        smmu->DestroyVm(vmB);
    }

    const UINT32 live = smmu->LiveProcVmCount();
    if (live != 0) {
        LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                  "per-proc isolation self-test leaked %u VM(s) after cleanup\n", live);
        if (r == Result::Ok) r = Result::MemoryFailed;
    }
    if (r != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                  "per-proc SMMU isolation self-test FAILED at stage %d (%s), live_vms=%u\n",
                  (INT32)stage, ResultName(r), live);
        return r;
    }
    LOG_INFO(TAG_GPU, GPU_SELFTEST,
             "per-proc SMMU isolation self-test PASSED: vmA=%u(0x%x) vmB=%u(0x%x) "
             "same VA=0x%llx, live_vms=%u, pt_used=%u\n",
             vmA, magicA_seen, vmB, magicB_seen,
             (unsigned long long)kSameVa, live, smmu->PtPoolUsedTables());
    return Result::Ok;
#else
    /* host 构建没有 IOKit 分配器（AllocMapped 返回 Unsupported），本自检不适用。 */
    return Result::Unsupported;
#endif
}

Result PublishAccelerator(GpuDevice *device)
{
#ifdef DAGU_GPU_KERNEL
    if (!device) return Result::Argument;
    if (gService) return Result::Ok;   /* 幂等 */

    /* v116：先读 boot-arg + 建退休锁 + 分配 4 KiB 状态页。必须在 gInfo.params.flags
     * 之前 —— 那三个能力位就是由这里的开关决定的，晚一步宣告出去就是错的。 */
    InitV116RetireQueue();

    A650AcceleratorService *service = new A650AcceleratorService;
    if (!service) return Result::MemoryFailed;
    if (!service->init() || !service->attach(IOService::getPlatform())) {
        service->release();
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "service init/attach failed\n");
        return Result::PublishFailed;
    }
    /* 名字与属性：userland 靠 `NativeAdrenoGpu` 找到服务，靠这些属性判断 ABI 版本。 */
    service->setName("NativeAdrenoGpu");
    service->setProperty("IOClass", "A650AcceleratorService");
    service->setProperty("NativeAdrenoAbiVersion", (UINT64)abi::kVersion, 32);
    service->setProperty("NativeAdrenoInputBits", (UINT64)32, 32);
    service->setProperty("NativeAdrenoOutputBits", (UINT64)36, 32);
    service->setProperty("AGXAccelerator", kOSBooleanTrue);
    /* Metal 的发现流程：匹配 IOAcceleratorES → 读 MetalPluginName → 加载该 bundle。
     * 值先指向我们计划中的插件名；真正的插件还没写，这只用于"是否有人来探测"的观测。 */
    service->setProperty("MetalPluginName", "NativeAdrenoMetal");
    service->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");

    /* 探测 + **发布一个真正的 `IOAcceleratorES` 子类实例**（Metal 发现目标）。
     *
     * 为什么不继承：我们的 kext 在内核启动早期加载，而 `IOAcceleratorES` 的元类符号
     * 要等 `com.apple.iokit.IOGPUFamily` 加载后才存在；在 kext 里静态继承会让加载期
     * 符号解析失败，**整个 GPU kext 起不来**（连 GMU/CP 都一起没了）。
     * 这里改成运行时用 Apple 的元类直接 alloc 一个实例，再把属性挂上去发布：
     * 它的类名就是 `IOAcceleratorES`，Metal 的发现流程（IOServiceMatching("IOAcceleratorES")
     * → 读 MetalPluginName）才能看到我们。alloc 失败就只是少一个服务，不影响现有链路。 */
    {
        const OSReturn kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
        const OSSymbol *sym = OSSymbol::withCStringNoCopy("IOAcceleratorES");
        const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
        const unsigned size = mc ? mc->getClassSize() : 0u;
        LOG_DEBUG(TAG_GPU, GPU_PROBE,
            "IOGPUFamily load=0x%x IOAcceleratorES metaclass=%p classSize=%u (expect 136)\n",
            (UINT32)kr, (const void *)mc, size);

        /* 防御性检查（对照参考机 J716fGpuProbe.cpp:1159-1178）：kext 没装成功，或父元类
         * 尺寸不是预期的 136，就不在错误的父类上发布 AGXAccelerator——少一个服务，
         * 不影响现有链路（GMU/CP/user client 照跑）。 */
        const BOOL parentOk = (kr == kOSReturnSuccess && mc != nullptr && mc->getClassSize() == 136);
        if (!parentOk) {
            LOG_ERROR(TAG_GPU, GPU_PROBE,
                "AGXAccelerator skipped: IOGPUFamily load=0x%x metaclass=%p classSize=%u (expect 136)\n",
                (UINT32)kr, (const void *)mc, size);
        }

        /* 真继承路径：AGXAccelerator 由 scripts/dagu/dagu-gpu-accelerator.py 预编译成
         * 一个 staging 过的对象（静态初始化器已从 __DATA,__mod_init_func 移出），
         * 父元类符号用 `.set` 钉在审计地址上。这里先把它"注册进"元类表再实例化。
         * 该 TU 未参与链接时（例如只跑 host 测试），弱引用为空，退回普通 IOService。 */
        if (parentOk && &dagu_accelerator_create) {
            IOService *agx = dagu_accelerator_create();
            /* 必须像普通服务一样先 attach 到平台专家，否则 registerService() 会报
             * "not registry member at registerService()"（该实例当时还不是注册表成员）。 */
            if (agx && agx->init() && agx->attach(IOService::getPlatform())) {
                agx->setName("AGXAccelerator");
                agx->setProperty("MetalPluginName", dagu_syshook_gpu_metal_plugin_name());
                agx->setProperty("MetalPluginClassName", dagu_syshook_gpu_metal_plugin_class());
                agx->setProperty("NativeSandboxGrantProcess",
                                 dagu_syshook_sandbox_clients(SYSHOOK_ROLE_GPU));
                agx->setProperty("AGXAccelerator", kOSBooleanTrue);
                agx->registerService();
                gAgxService = agx;
                LOG_DEBUG(TAG_GPU, GPU_PROBE,
                    "=== published AGXAccelerator (real IOAcceleratorES subclass) ===\n");

                /* 一次性判据：用**与 Metal 相同的匹配字典**查一次注册表，确认我们的实例
                 * 会被 IOServiceMatching("IOAcceleratorES") 命中。这样即使本轮没有进程
                 * 初始化 Metal（显示栈没起来时就是如此），也能证明"发现链路"本身是通的。 */
                /* 先看我们是否已被登记进元类实例集合。`registerService()` 只在
                 * `gIOCatalogue->findDrivers()` 返回非空时才调 `addInstance()`（IOService.cpp:5329），
                 * 而我们的加速器没有任何 personality 会来驱动它 ⇒ 正常路径永远不会登记，
                 * 于是 `IOServiceMatching("IOAcceleratorES")`（Metal 的发现方式）看不到我们。
                 * 这里按需补一次登记：applyToInstances 支持嵌套集合，子类实例会被父类名查到。 */
                {
                    const OSSymbol *self = OSSymbol::withCStringNoCopy("AGXAccelerator");
                    bool tracked = false;
                    OSDictionary *own = IOService::serviceMatching("AGXAccelerator");
                    if (own) {
                        OSIterator *found = IOService::getMatchingServices(own);
                        if (found) {
                            tracked = found->getNextObject() != nullptr;
                            found->release();
                        }
                        own->release();
                    }
                    /* 元类身份探针：确认我们的类确实挂在 Apple 的 IOAcceleratorES 之下。
                     * 若 super 为空或名字不对，说明 `.set` 只影响了注册参数、并没建立亲缘关系，
                     * 那么补 addInstance 也不会让父类名查到我们。 */
                    {
                        const OSMetaClass *mine = agx->getMetaClass();
                        const OSMetaClass *super = mine ? mine->getSuperClass() : nullptr;
                        LOG_DEBUG(TAG_GPU, GPU_PROBE,
                            "accelerator metaclass=%p class=%s super=%p superClass=%s\n",
                            (const void *)mine,
                            (mine && mine->getClassName()) ? mine->getClassName() : "-",
                            (const void *)super,
                            (super && super->getClassName()) ? super->getClassName() : "-");
                    }
                    if (!tracked) {
                        agx->getMetaClass()->addInstance(agx);
                        LOG_DEBUG(TAG_GPU, GPU_PROBE,
                            "accelerator instance registered manually (no driver would)\n");
                    }

                    /* 让 IOKit 真正"驱动"一个加速器实例。
                     * 为什么必需：`IOServiceMatching("X")` 走 copyExistingServices(matching,
                     * kIOServiceMatchedState, ...)（IOService.cpp:6569），而 matched 状态只在
                     * 有驱动 probe 成功后才置位（doServiceMatch/probeCandidates）。
                     * 我们自己发布的实例没有 personality 会来驱动它，永远进不了该状态，
                     * Metal 的发现查询就会把它过滤掉。
                     * 做法：往 IOCatalogue 登记一条 personality {IOClass=AGXAccelerator,
                     * IOProviderClass=IOResources}，由 IOKit 实例化、attach、start —— 那个实例
                     * 会被正常匹配，属性在 AGXAccelerator::start() 里设置。 */
                    {
                        OSDictionary *personality = OSDictionary::withCapacity(4);
                        OSArray *drivers = OSArray::withCapacity(1);
                        if (personality && drivers) {
                            /* OSDictionary 的值必须是 OSObject：字符串要显式建 OSString。 */
                            OSString *klass = OSString::withCString("AGXAccelerator");
                            OSString *provider = OSString::withCString("IOResources");
                            if (klass) {
                                personality->setObject("IOClass", klass);
                                klass->release();
                            }
                            if (provider) {
                                personality->setObject("IOProviderClass", provider);
                                provider->release();
                            }
                            personality->setObject("IOObjectRetain", kOSBooleanFalse);
                            OSNumber *score = OSNumber::withNumber(1000ULL, 32);
                            if (score) {
                                personality->setObject("IOProbeScore", score);
                                score->release();
                            }
                            drivers->setObject(personality);
                            if (gIOCatalogue && gIOCatalogue->addDrivers(drivers, true)) {
                                LOG_DEBUG(TAG_GPU, GPU_PROBE,
                                    "accelerator personality registered (IOClass=AGXAccelerator "
                                    "provider=IOResources) -> IOKit will drive one instance\n");
                            } else {
                                LOG_ERROR(TAG_GPU, GPU_PROBE,
                                    "accelerator personality registration failed\n");
                            }
                        }
                        if (drivers) drivers->release();
                        if (personality) personality->release();
                    }
                    if (self) self->release();
                }
            } else {
                LOG_ERROR(TAG_GPU, GPU_PROBE,
                    "AGXAccelerator staging failed (kept plain IOService)\n");
                if (agx) agx->release();
            }
        } else if (parentOk) {
            LOG_ERROR(TAG_GPU, GPU_PROBE,
                "accelerator TU not linked; plain IOService only (Metal cannot discover us)\n");
        }
        if (sym) sym->release();
    }
    gDevice = device;
    /* v118：把"读硬件退休 fence"的只读钩子交给 irq/ —— ISR 的 FenceRetire 打点与
     * 显示 watch 的 Dekker 已达检查都要在硬中断上下文里取这个值。钩子只做指针 +
     * volatile 读：无锁、不分配、不碰 MMIO。 */
    irq::SetRetiredFenceReader(&ReadRetiredForIrq);
    if (device->Smmu() && gArena.Init(device->Smmu()) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "bo arena init failed\n");
    }
    /* GAP-22 Phase 2 真机开机隔离自检：此时 GMU/CP 都活着、split_cb_ 已定、arena 已
     * 初始化，且**还没有任何用户连接**。跑一次双 VM + 同 VA 的 CP_MEM_WRITE 互不
     * 串扰自检（约 2 ms），失败只记日志、不阻断发布（引擎本身是好的，只是每进程
     * 页表隔离出了问题 —— 之后每个连接的 BoMap 都会自己报错，现场能对上）。 */
    {
        const Result iso = SelfTestPerProcIsolation();
        if (iso == Result::Ok) {
            LOG_INFO(TAG_GPU, GPU_SELFTEST, "per-proc SMMU isolation verified at boot\n");
        } else if (iso != Result::Unsupported) {
            /* v116 fail-closed：per-proc 自检是比 StartupTtbrProbe 更强的端到端证据 ——
             * 它在 **Cp 模式**下把 9 词 CP_SMMU_TABLE_UPDATE 前导 + 真实 IB + fence
             * 打进同一笔提交，跨两个 VM 各跑一次，再 CPU 读回魔数。这里失败而仍留在
             * Cp 模式，等于把一个"跨进程切表不可靠"的引擎交给用户态（包可能在错误
             * 的页表里执行）。所以**降级回 Cpu 模式**：多花 5–8 ms drain，但 v115b
             * 语义 100% 保持。此时还没有任何用户连接，改模式是安全的。 */
            GpuCp *const cp = device ? device->Cp() : nullptr;
            if (cp && cp->GetTtbrSwitchMode() == GpuCp::TtbrSwitchMode::Cp) {
                cp->SetTtbrSwitchMode(GpuCp::TtbrSwitchMode::Cpu);
                LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                          "per-proc isolation failed under Cp table switch -> demoted to CPU "
                          "TTBR0 switch (fail-closed)\n");
            }
            LOG_ERROR(TAG_GPU, GPU_SELFTEST,
                      "per-proc SMMU isolation self-test failed: %s (engine stays up)\n",
                      ResultName(iso));
        }
    }

    gInfo.params.abi_version = abi::kVersion;
    gInfo.params.input_bits = 32;
    gInfo.params.output_bits = 36;
    /* 能力位：
     *  - **OwnedCoherent 必须宣告**：Turnip 只在 has_cached_coherent_memory 为真时创建
     *    `DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT|HOST_CACHED` 这一种内存类型
     *    （tu_device.cc:1768-1778），而 metal2vulkan 的 runtime floor 会逐项检查内存类型
     *    （floor.rs:305-340，含 RING_MEMORY = DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT）。
     *    缺了它 floor 直接判定 BelowFloor，桥接层于是**根本不会调用 vkCreateDevice** ——
     *    真机表现就是"枚举完成、连接关闭、再无第二次 open"，最后的错误只剩
     *    `Vulkan devices: VK_ERROR_INITIALIZATION_FAILED`。
     *    与之对应的实现约定：这类 BO 对 CPU 可缓存、对 GPU 写回一致；我们的 arena 目前
     *    统一给非缓存映射，后续要按 writeback 参数区分（已记在 ARCHITECTURE 待办）。
     *  - **HostImport(16) 已实现**：支持 AdrenoMetal 导入 IOSurface / host 页
     *    （VK_EXT_external_memory_host）。
     *  - **SubmitManifest(19) / SurfaceGen(20)：v116 起实现并宣告**（bit3）。
     *    Turnip 看到这一位才会走方法 19（manifest），我们才能按子区间刷 cache、
     *    而不是每次 Submit/WaitFence 全量 dc civac —— 这是 v116 根治 120 fps
     *    `CacheMaint` 瓶颈的入口。`dagu-gpu-manifest=0` 时**不宣告**，行为退回 v115b。
     *  - **SubmitManifestSeed(bit4)**：manifest 里带 24 B `cpu_tag`（客户端用来标记
     *    "这批字节是谁改的"），我们据此做 Seed-Skip（同 tag + 同区间 = 没脏，不用刷）。
     *    依赖 manifest；`dagu-gpu-manifest-seed=0` 时不宣告。
     *  - **StatusPage(bit5)**：方法 21 的 4 KiB 只读共享状态页（这里通过
     *    `IOConnectMapMemory64(kStatusPageType='STAT')` 映射）。用户态用它零陷入地
     *    看 submitted/retired/fault_epoch，不必再靠 WaitFence 轮询去"问进度"。
     *    `dagu-gpu-status-page=0` 时不宣告。 */
    {
        /* 三个开关由 InitV116RetireQueue() 一次性读好（boot-arg 默认全开）。 */
        UINT32 flags = abi::kParamsHostImport | abi::kParamsOwnedCoherent;
        const UINT32 v116 = V116FeatureFlags();
        if (v116 & 2u) flags |= abi::kParamsSubmitManifest;
        if (v116 & 4u) flags |= abi::kParamsSubmitManifestSeed;
        if (v116 & 1u) flags |= abi::kParamsStatusPage;
        gInfo.params.flags = flags;
    }
    gInfo.params.max_bo_bytes = 1ull << A650BoArena::kMaxBoShift;
    FillDeviceInfoAbi(&gInfo.info);

    /* 把我们的 user client 创建逻辑交给加速器类（放在自检与 gInfo 填完之后，
     * 避免早到的用户进程在 SelfTestPerProcIsolation / gInfo 完成前抢进 MakeUserClient）。 */
    if (&dagu_accelerator_set_new_user_client) {
        dagu_accelerator_set_new_user_client(reinterpret_cast<void *>(&MakeUserClient));
    }

    service->registerService();
    gService = service;

#ifdef DAGU_GPU_KERNEL
    /* HWMonitor v3: only now are the GMU/engine counters safe to read (see the note on
     * dagu_gpu_get_monitor_stats below). Registration is idempotent. */
    dagu_gpu_monitor_register_nodes();
#endif

    /* v116：退休线程。放在 registerService 之后 —— 服务已经可以被打开，但从这一刻起
     * 每一次 CP_CACHE_FLUSH_TS 中断都会把它唤醒，把 scoped cache 维护和状态页
     * 更新在几十微秒内做完（WaitFence 因此几乎总是走 0 µs 快路径）。 */
    StartV116RetireWorker();
    /* GAP-15：DCVS 后台线程（仅 dagu-gpu-dcvs=1 启动；默认 0）。 */
    StartDcvsWorker();

    /* GPU addon 的写入/挂载结果（kern_exec.c 里的全局计数器，非 static，可直接读）。
     * 这是"addon 到底装没装上、daemons 挂没挂上"的唯一现成证据：
     *   addon_stage/status  = addons（→ /System/Library/Extensions）挂载
     *   addon2_stage/status = daemons（→ /System/Library/LaunchDaemons）挂载
     *   files/written/failed/error = native_gpu_addon_install 的写入结果
     * 0 = 成功，负数/-1 = 尚未执行或失败。 */
    LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
        "gpu addon: extensions stage=%d status=%d, daemons stage=%d status=%d, "
        "files=%d written=%d failed=%d error=%d\n",
        native_gpu_addon_stage, native_gpu_addon_status,
        native_gpu_addon2_stage, native_gpu_addon2_status,
        native_gpu_addon_files, native_gpu_addon_written,
        native_gpu_addon_failed, native_gpu_addon_error);
    LOG_INFO(TAG_GPU, GPU_PUBLISH,
        "=== published: NativeAdrenoGpu (abi=%u, open type=0x%x, bo arena: %s) ===\n",
        (UINT32)abi::kVersion, (UINT32)abi::kPluginOpenType,
        gArena.Ready() ? "ready" : "absent");
    return Result::Ok;
#else
    (void)device;
    gHostPublished = true;
    LOG_INFO(TAG_GPU, GPU_PUBLISH, "host build: publish recorded (no IOKit)\n");
    return Result::Ok;
#endif
}

} // namespace dagu_gpu

#ifndef DAGU_GPU_KERNEL
/* host 构建：没有 CP、没有状态页、也没有退休线程。三个退休入口退化成空操作，
 * 但仍然**定义**出来 —— host 单测链接同名符号不会失败，行为上是"无事可做"。 */
namespace dagu_gpu {
VOID RecordSubmittedJob(UINT32 fence, const VOID *owner, BOOL manifest_complete,
                        const ScopedAccess *accesses, UINT32 access_count)
{
    (void)fence;
    (void)owner;
    (void)manifest_complete;
    (void)accesses;
    (void)access_count;
}
VOID RetireCompletedJobs() {}
VOID CancelOwnerRetireJobs(const VOID *owner) { (void)owner; }
} // namespace dagu_gpu
#endif

extern "C" void dagu_gpu_get_monitor_stats(uint32_t *active, uint32_t *req_mhz,
                                           uint64_t *busy_ticks, uint32_t *fences)
{
    if (active) *active = 0;
    if (req_mhz) *req_mhz = 0;
    if (busy_ticks) *busy_ticks = 0;
    if (fences) *fences = 0;
#ifdef DAGU_GPU_KERNEL
    /* Only touch state after PublishAccelerator() finished (StartGmu + StartEngine +
     * registerService all completed). Before that, GPU clocks/power may be off and
     * any MMIO read could SError. */
    void *svc = __atomic_load_n(&dagu_gpu::gService, __ATOMIC_ACQUIRE);
    dagu_gpu::GpuDevice *dev = __atomic_load_n(&dagu_gpu::gDevice, __ATOMIC_ACQUIRE);
    if (!svc || !dev) return;

    if (active) *active = 1u;
    /* M5：异步提交后 gFenceSeq/issued 是“发出去的号”，不是“CP 已完成的号”。
     * 遥测这一栏（串口 `gpu_fence=` / `f=`）要的是“CP 真的完成到哪”，所以报
     * **retired**；issued 由 dagu_gpu_get_async_stats() 的 `iss=` 单列。正常时两者相等
     * （真机 iss==ret==gpu_fence），既有读数不变；异步挂死时 issued 会一路领先 retired，
     * 此时报 issued 等于把“发出去多少”当成“完成多少”，是虚假的健康信号。
     * FenceProgress 不可用（未就绪/中毒）时回退到 gFenceSeq。 */
    if (fences) {
        UINT32 issued = 0, retired = 0;
        dagu_gpu::GpuCp *cp = dev->Cp();
        *fences = (cp && cp->FenceProgress(&issued, &retired))
                      ? retired
                      : __atomic_load_n(&dagu_gpu::gFenceSeq, __ATOMIC_RELAXED);
    }

    const dagu_gpu::GpuPlatformData &d = dev->Data();
    if (req_mhz) {
        /* GAP-15：暴露运行期真实当前频率（DCVS 成功切频后同步更新；未启用时恒为
         * 启动顶档 670 MHz）。与 OPP 表同源，441.6 MHz 显示为 442。 */
        const UINT32 cur_mhz =
            __atomic_load_n(&dagu_gpu::dcvs::gCurFreqMhz, __ATOMIC_RELAXED);
        if (cur_mhz != 0u) {
            *req_mhz = cur_mhz;
        } else {
            const UINT32 perf = (d.perf_index >= 1u && d.perf_index <= 7u) ? d.perf_index : 7u;
            if (perf < d.gfx_count) *req_mhz = d.gfx[perf].freq_khz / 1000u;
        }
    }

    /* A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L/H (a6xx_reg.h:1016-1017: 0x1F844/0x1F845).
     * Enabled in A650Cp::HwInit() (kGmuPwrCntEnable=1, kGmuPwrCntSel0 low byte=0x20).
     * Lives in GMU CX window (gmu2gpu_offset=0x1A800 -> dword 0x5044/0x5045); counts
     * GPU busy cycles on the 19.2 MHz XO clock. Pure read-only, hi-lo-hi tear guard. */
    if (busy_ticks) {
        dagu_gpu::GpuIo *io = dev->Io();
        if (io) {
            constexpr UINT32 kXoClk0Lo = 0x5044u;
            constexpr UINT32 kXoClk0Hi = 0x5045u;
            UINT32 hi1 = 0, lo = 0, hi2 = 0;
            for (unsigned attempt = 0; attempt < 3u; ++attempt) {
                hi1 = io->Read(dagu_gpu::Window::Gmu, kXoClk0Hi * 4u);
                lo  = io->Read(dagu_gpu::Window::Gmu, kXoClk0Lo * 4u);
                hi2 = io->Read(dagu_gpu::Window::Gmu, kXoClk0Hi * 4u);
                if (hi1 == hi2) break;
            }
            *busy_ticks = ((uint64_t)hi2 << 32) | (uint64_t)lo;
        }
    }
#endif
}

/* ---- GPU 真中断（M6）的遥测出口 --------------------------------------------------------
 * 给 package/UsbDagu/DaguUsbCdc.cpp 的 `stats` 回复用（它按 weak_import 引入，符号不在
 * 就不打印）。数据全部来自 ISR 的记账（irq/A650Irq.cpp），这里只做无锁读：
 *   attached  1 = armcpu_spi_attach(SPI 300) 成功
 *   masked    1 = 线当前被我们 mask 着（含 attach 后到 Start 前、以及风暴/hang 关线）
 *   count     ISR 进入次数           wakes  bit20 CP_CACHE_FLUSH_TS（fence 落地）次数
 *   sleeps    fence 等待真的 block 的次数           errs  bit9 CP_HW_ERROR 次数
 *   hangs     bit23 RBBM_HANG_DETECT 次数          seen  累计 ack 过的状态位或
 * 任何一项都可以传 NULL。放在未加锁的路径上：这些是计数器，不是一致快照。 */
extern "C" void dagu_gpu_get_irq_stats(uint32_t *attached, uint32_t *masked, uint32_t *count,
                                       uint32_t *wakes, uint32_t *sleeps, uint32_t *errs,
                                       uint32_t *hangs, uint32_t *seen)
{
    if (attached) *attached = __atomic_load_n(&dagu_gpu::irq::gIrqAttached, __ATOMIC_RELAXED);
    if (masked) *masked = __atomic_load_n(&dagu_gpu::irq::gIrqMasked, __ATOMIC_RELAXED);
    if (count) *count = __atomic_load_n(&dagu_gpu::irq::gIrqCount, __ATOMIC_RELAXED);
    if (wakes) *wakes = __atomic_load_n(&dagu_gpu::irq::gIrqFenceWakes, __ATOMIC_RELAXED);
    if (sleeps) *sleeps = __atomic_load_n(&dagu_gpu::irq::gIrqSleeps, __ATOMIC_RELAXED);
    if (errs) *errs = __atomic_load_n(&dagu_gpu::irq::gIrqCpHwErrors, __ATOMIC_RELAXED);
    if (hangs) *hangs = __atomic_load_n(&dagu_gpu::irq::gIrqHangs, __ATOMIC_RELAXED);
    if (seen) *seen = __atomic_load_n(&dagu_gpu::irq::gIrqSeen, __ATOMIC_RELAXED);
}

/* ---- M5 异步提交遥测 ----------------------------------------------------------------
 * 串口 `[usb] GPU-IRQ: ...` 行末尾的 ` async=1 iss=123 ret=123` 来自这里（DaguUsbCdc.cpp
 * 以 weak_import 引用；符号不在就只是不打印尾部）。三项都是无锁读：
 *   async_on  1 = dagu-gpu-async=1，Submit 入环即返
 *   issued    最后一个真的进了环的 seq（A650Cp::issued_seq_）
 *   retired   CP 已写回 memptrs.fence 的 seq
 * 未 publish / 无 Cp / CP 未就绪时全部为 0（串口行仍然会出现，方便区分“没开”与“没读到”）。
 * 任何一项都可以传 NULL。 */
extern "C" void dagu_gpu_get_async_stats(uint32_t *async_on, uint32_t *issued, uint32_t *retired)
{
    if (async_on) *async_on = 0;
    if (issued) *issued = 0;
    if (retired) *retired = 0;
#ifdef DAGU_GPU_KERNEL
    /* gDevice 只在 kernel 构建里存在（host 没有 IOKit 发布链）；host 构建保持全 0，
     * 与“未 publish”同一语义 —— 串口行仍然会出现，方便区分“没开”与“没读到”。 */
    dagu_gpu::GpuDevice *dev = __atomic_load_n(&dagu_gpu::gDevice, __ATOMIC_ACQUIRE);
    if (!dev) return;
    dagu_gpu::GpuCp *cp = dev->Cp();
    if (!cp) return;
    if (async_on) *async_on = cp->AsyncEnabled() ? 1u : 0u;
    UINT32 i = 0, r = 0;
    if (!cp->FenceProgress(&i, &r)) return;
    if (issued) *issued = i;
    if (retired) *retired = r;
#endif
}

/* ---- GPU 性能遥测：VM 切表 + CP_RB_WPTR 重试 ------------------------------------------
 * 给 package/UsbDagu/DaguUsbCdc.cpp 的性能行用（weak_import；符号不在就不打印）。
 * 数据全部来自 A650Cp 的记账（cp/A650Cp.cpp），这里只做无锁读，**不碰 MMIO**：
 *   vm_switches                CB0.TTBR0 真正切表的次数（同 VM 连发走快路径，不计数）
 *   vm_drain_us_total / _max   切表前"等全部在途工作 retire"的累计 / 最大微秒数
 *                              —— 真机上它直接等于跨进程提交的停顿，perf 里要能看见
 *   wptr_writes                CP_RB_WPTR 写入尝试次数
 *   wptr_retries               GMU AHB fence 没放开导致的 fenced 重试次数
 *   wptr_fails                 最终写不出去（fail-closed）的次数，非 0 即 CP 侧故障
 * 任何一项都可以传 NULL；未 publish / 无 Cp 时全部为 0（与"没开"同语义，串口行仍出现）。 */
extern "C" void dagu_gpu_get_perf_stats(uint64_t *vm_switches, uint64_t *vm_drain_us_total,
                                        uint64_t *vm_drain_us_max, uint64_t *wptr_writes,
                                        uint64_t *wptr_retries, uint64_t *wptr_fails)
{
    if (vm_switches) *vm_switches = 0;
    if (vm_drain_us_total) *vm_drain_us_total = 0;
    if (vm_drain_us_max) *vm_drain_us_max = 0;
    if (wptr_writes) *wptr_writes = 0;
    if (wptr_retries) *wptr_retries = 0;
    if (wptr_fails) *wptr_fails = 0;
#ifdef DAGU_GPU_KERNEL
    dagu_gpu::GpuDevice *dev = __atomic_load_n(&dagu_gpu::gDevice, __ATOMIC_ACQUIRE);
    if (!dev) return;
    dagu_gpu::GpuCp *cp = dev->Cp();
    if (!cp) return;
    cp->VmSwitchStats(vm_switches, vm_drain_us_total, vm_drain_us_max);
    cp->WptrRetryStats(wptr_writes, wptr_retries, wptr_fails);
#endif
}

#ifdef DAGU_GPU_KERNEL
/* ---- Display-side GPU fence queries (NativeLegacyDisplay's gpuWrote) ------------------------
 * The display driver asks from its work loop while a swap is waiting for validation, so these
 * must never block, allocate or take a GPU lock: a slow answer is a stalled swap.
 *
 * M5：Submit 可能是异步的（dagu-gpu-async=1 时 A650Cp::SubmitIbs 把包推进环就返回），
 * 所以 "gFenceSeq 已经发出去" 不再等于 "CP 已经完成它"。答案改由 A650Cp::FenceProgress() 给：
 *   issued  = 最后一个**真的进了环**的 seq（release 发布）
 *   retired = CP 已写回 memptrs.fence 的值
 * 返回 false（未就绪 / CP 已中毒）时显示端必须**继续等**，绝不能当成完成：GPU 还在写
 * scanout 时报告"已完成"就是把半帧新、半帧旧拼上去（红线 #2 撕屏）。只有"还没 publish"
 * 的开机窗口回答 (0, 0, true)，否则第一帧会去等一个永远不来的 fence，把启动画面顶死。
 *
 * The struct repeats NativeLegacyDisplay.cpp's private NativeAdrenoSurfaceFenceInfo byte for byte
 * (the class's ABI does not publish it, so it cannot be shared through a header).
 *
 * native_adreno_fences_detail is defined too: the display uses it for frames it presents through
 * the CPU copy path (no direct slot), and without it that path would query the all-zero stub.
 */
namespace {
/* true = 给出的 issued/retired 可信（或处于"尚未 publish"的启动窗口，按 0/0 放行）；
 * false = 现在没有可信进度，调用方必须按"未完成"处理。绝不阻塞、不分配、不拿 GPU 锁。 */
bool DaguFenceProgress(UINT32 *issued, UINT32 *retired)
{
    dagu_gpu::A650AcceleratorService *svc =
        __atomic_load_n(&dagu_gpu::gService, __ATOMIC_ACQUIRE);
    dagu_gpu::GpuDevice *dev = __atomic_load_n(&dagu_gpu::gDevice, __ATOMIC_ACQUIRE);
    if (!svc || !dev) {
        /* 开机早期（PublishAccelerator 还没跑）：没有 GPU 在画，等价于"已经完成"。 */
        if (issued) *issued = 0;
        if (retired) *retired = 0;
        return true;
    }
    dagu_gpu::GpuCp *cp = dev->Cp();
    if (!cp) {
        if (issued) *issued = 0;
        if (retired) *retired = 0;
        return true;
    }
    UINT32 i = 0, r = 0;
    if (!cp->FenceProgress(&i, &r)) return false;
    if (issued) *issued = i;
    if (retired) *retired = r;
    return true;
}
} // namespace

struct NativeAdrenoSurfaceFenceInfo {
    UINT32 global_submitted;
    UINT32 global_retired;
    UINT32 ring_done[2];
    UINT32 surf_target[2];
    UINT32 recovery_epoch;
    UINT32 detail_state;
    UINT32 flags;
};

extern "C" bool native_adreno_fences(UINT32 *submitted, UINT32 *retired)
{
    return DaguFenceProgress(submitted, retired);
}

extern "C" bool native_adreno_fences_detail(UINT32 *submitted, UINT32 *retired, UINT32 *detail)
{
    UINT32 issued = 0, ret = 0;
    if (!DaguFenceProgress(&issued, &ret)) return false;
    if (submitted) *submitted = issued;
    if (retired) *retired = ret;
    /* detail[2] = 2（在途）/ 3（已 retire）：显示端只把它打进 trace，但现场靠这一位区分
     * "显示在等" 和 "显示已经放行"。 */
    if (detail) {
        detail[0] = issued;
        detail[1] = ret;
        detail[2] = (issued == ret) ? 3u : 2u;
    }
    return true;
}

extern "C" bool native_adreno_surface_fence(UINT64 first_pa, UINT64 mid_pa, UINT64 last_pa,
                                            NativeAdrenoSurfaceFenceInfo *info)
{
    (void)first_pa; (void)mid_pa; (void)last_pa;
    if (!info) return false;
    UINT32 issued = 0, retired = 0;
    if (!DaguFenceProgress(&issued, &retired)) return false;
    info->global_submitted = issued;
    info->global_retired = retired;
    info->ring_done[0] = retired;
    info->ring_done[1] = 0;
    /* **绝不能再填 0**：NativeLegacyDisplay.cpp:926-928 把 surf_target[i]==0 当作"该 pipe
     * 没有要求"，surfDone 于是立刻为真 —— 显示会在 GPU 还没写完 scanout 时就把旧帧换上去
     * （红线 #2 撕屏，正是这个字段从前填 0 埋的雷）。这里填本次提交的 issued。 */
    info->surf_target[0] = issued;
    info->surf_target[1] = 0;
    info->recovery_epoch = 0;           /* no GPU recovery epoch on this port */
    info->detail_state = 2;             /* 2 = 有可信进度（与 detail[2] 同语义） */
    info->flags = 0;
    return true;
}
#endif

/* ---- v116 遥测：定向 cache 维护 / 退休队列 / 状态页 --------------------------------
 * 给 package/UsbDagu/DaguUsbCdc.cpp 的 v116 统计行与 Perfetto 对照用（weak_import；
 * 符号不在就不打印）。全部是计数器/水位，无锁读，**绝不碰 MMIO**：
 *   cp_sw         CP_SMMU_TABLE_UPDATE 硬件切表的累计次数
 *   cache_flushes 真的做过 dc civac 的 BO 次数（v116 起只刷命中 manifest 的子区间）
 *   cache_skips   因为"没命中 / 纯 READ / Seed-Skip 命中"而一个字节都没碰的 BO 次数
 *   retire_jobs   退休队列真正处理过的作业数（一条提交只算一次）
 *   status_pub    4 KiB 状态页的 seqlock 发布次数
 *   flags         bit0 status_page_on, bit1 manifest_on, bit2 manifest_seed_on,
 *                 bit3 cp_ttbr_mode（1 = CB0 切表已经用 CP_SMMU_TABLE_UPDATE 硬件完成）
 * 任何一项都可以传 NULL；未 publish / 无 Cp 时置 0（与既有几个遥测出口同语义：
 * 串口行仍然会出现，方便区分"没开"与"没读到"）。返回值 = 是否真的读到了 CP。
 */
extern "C" BOOL dagu_gpu_get_v116_stats(UINT64 *cp_sw, UINT64 *cache_flushes,
                                        UINT64 *cache_skips, UINT64 *retire_jobs,
                                        UINT64 *status_pub, UINT32 *flags)
{
    if (cp_sw) *cp_sw = 0;
    if (cache_flushes) *cache_flushes = 0;
    if (cache_skips) *cache_skips = 0;
    if (retire_jobs) *retire_jobs = 0;
    if (status_pub) *status_pub = 0;
    if (flags) *flags = 0;
    BOOL ok = false;
#ifdef DAGU_GPU_KERNEL
    UINT64 flushes = 0, skips = 0;
    dagu_gpu::gArena.CacheMaintStats(&flushes, &skips);
    if (cache_flushes) *cache_flushes = flushes;
    if (cache_skips) *cache_skips = skips;

    UINT32 feat = dagu_gpu::V116FeatureFlags();
    UINT32 out_flags = feat & 7u;
    UINT64 jobs = 0, pubs = 0;
    dagu_gpu::RetireQueueStats(&jobs, &pubs, nullptr, nullptr, nullptr);
    if (retire_jobs) *retire_jobs = jobs;
    if (status_pub) *status_pub = pubs;

    dagu_gpu::GpuDevice *dev = __atomic_load_n(&dagu_gpu::gDevice, __ATOMIC_ACQUIRE);
    dagu_gpu::GpuCp *cp = dev ? dev->Cp() : nullptr;
    if (cp) {
        ok = TRUE;
        UINT64 cp_switches = 0, cpu_switches = 0;
        cp->CpTableSwitchStats(&cp_switches, &cpu_switches);
        if (cp_sw) *cp_sw = cp_switches;
        /* bit3：CB0 切表是走 CP 硬件（CP_SMMU_TABLE_UPDATE）还是 CPU 写 TTBR0。
         * 这是 v116 另一个 phase 的成果，放这里是为了 Perfetto 上能一眼对上。 */
        if (cp->GetTtbrSwitchMode() == dagu_gpu::GpuCp::TtbrSwitchMode::Cp) out_flags |= 8u;
    }
    if (flags) *flags = out_flags;
#else
    (void)ok;
#endif
    return ok;
}

#ifdef DAGU_GPU_KERNEL
/* ---------------------------------------------------------------------------------------------
 * HWMonitor v3: `gpu.*` 节点。
 *
 * 数据源就是本文件已经导出的两个只读出口（dagu_gpu_get_monitor_stats 的 service/device 守卫、
 * dagu_gpu_get_irq_stats 的 ISR 记账），因此这里没有第二份真相、没有新的 MMIO 路径：注册完成
 * 之后 `kern.hw_mon_read`、`hwmon.read`、HUD 立刻看得到，而 HWMonitor 核心一行都不用改。
 * ------------------------------------------------------------------------------------------- */
namespace {

BOOL GpuNodeActive(VOID *, UINT64 *out)
{
    uint32_t active = 0;
    dagu_gpu_get_monitor_stats(&active, nullptr, nullptr, nullptr);
    *out = active;
    return true;
}

BOOL GpuNodeMhz(VOID *, UINT64 *out)
{
    uint32_t mhz = 0;
    dagu_gpu_get_monitor_stats(nullptr, &mhz, nullptr, nullptr);
    *out = mhz;
    return true;
}

BOOL GpuNodeFences(VOID *, UINT64 *out)
{
    uint32_t fences = 0;
    dagu_gpu_get_monitor_stats(nullptr, nullptr, nullptr, &fences);
    *out = fences;
    return true;
}

BOOL GpuNodeBusyTicks(VOID *, UINT64 *out)
{
    uint64_t ticks = 0;
    dagu_gpu_get_monitor_stats(nullptr, nullptr, &ticks, nullptr);
    *out = ticks;
    return true;
}

BOOL GpuNodeDcvsSwitches(VOID *, UINT64 *out)
{
    *out = __atomic_load_n(&dagu_gpu::dcvs::gDcvsSwitches, __ATOMIC_RELAXED);
    return true;
}

BOOL GpuNodeDcvsErrs(VOID *, UINT64 *out)
{
    *out = __atomic_load_n(&dagu_gpu::dcvs::gDcvsErrs, __ATOMIC_RELAXED);
    return true;
}

BOOL GpuNodeDcvsFused(VOID *, UINT64 *out)
{
    *out = __atomic_load_n(&dagu_gpu::dcvs::gDcvsFused, __ATOMIC_RELAXED);
    return true;
}

BOOL GpuNodeIrqCount(VOID *, UINT64 *out)
{
    uint32_t count = 0;
    dagu_gpu_get_irq_stats(nullptr, nullptr, &count, nullptr, nullptr, nullptr, nullptr, nullptr);
    *out = count;
    return true;
}

BOOL GpuNodeErrs(VOID *, UINT64 *out)
{
    uint32_t errs = 0;
    dagu_gpu_get_irq_stats(nullptr, nullptr, nullptr, nullptr, nullptr, &errs, nullptr, nullptr);
    *out = errs;
    return true;
}

void RegisterGpuNodes()
{
    struct Entry {
        const char *path;
        const char *unit;
        UINT32 level;
        HwMonReadU64Fn fn;
    };
    /* 型号是常量（BASIC）；active/freq_mhz/errors 是前端总览要的（BASIC）；
     * 中断/围栏计数是 DETAIL；忙计数要读 MMIO 计数器、代价最高，放 DEBUG。 */
    const Entry nodes[] = {
        {"gpu.active", "", HW_MON_LVL_BASIC, &GpuNodeActive},
        {"gpu.freq_mhz", "MHz", HW_MON_LVL_BASIC, &GpuNodeMhz},
        {"gpu.errors", "", HW_MON_LVL_BASIC, &GpuNodeErrs},
        {"gpu.fences", "", HW_MON_LVL_DETAIL, &GpuNodeFences},
        {"gpu.irq_count", "", HW_MON_LVL_DETAIL, &GpuNodeIrqCount},
        {"gpu.dcvs_switches", "", HW_MON_LVL_DETAIL, &GpuNodeDcvsSwitches},
        {"gpu.dcvs_errs", "", HW_MON_LVL_DETAIL, &GpuNodeDcvsErrs},
        {"gpu.dcvs_fused", "", HW_MON_LVL_DETAIL, &GpuNodeDcvsFused},
        {"gpu.busy_ticks", "tick", HW_MON_LVL_DEBUG, &GpuNodeBusyTicks},
    };
    (void)hw_mon_register_str("gpu.model", "gpu", "", HW_MON_LVL_BASIC, "Adreno 650");
    for (UINTN i = 0; i < sizeof(nodes) / sizeof(nodes[0]); ++i) {
        HwMonNodeDesc desc{};
        desc.path = nodes[i].path;
        desc.group = "gpu";
        desc.unit = nodes[i].unit;
        desc.kind = HW_MON_PULL;
        desc.level = nodes[i].level;
        desc.read_u64_fn = nodes[i].fn;
        desc.read_fn = nullptr;
        desc.ctx = nullptr;
        (void)hw_mon_register(&desc);
    }
}

}  // namespace

extern "C" void dagu_gpu_monitor_register_nodes()
{
    RegisterGpuNodes();
}
#endif /* DAGU_GPU_KERNEL */
