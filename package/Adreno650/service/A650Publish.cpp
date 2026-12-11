/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 服务发布面：A650AcceleratorService（普通服务与 AGXAccelerator 共用同一份 user client
 * 创建逻辑）、PublishAccelerator、内核内提交路径自测、addon 取证。
 * SK-02：AGXDeviceUserClient 拆到 A650UserClient.cpp，诊断助手拆到 diag/A650Diag.cpp。 */
#include "A650Accelerator.h"
#include "A650Abi.h"
#include "A650BoArena.h"
#include "GpuDevice.h"
#include "DebugUtil/DebugUtil.h"
/* ISR 记账（irq/A650Irq.cpp）：dagu_gpu_get_irq_stats() 的读源。本头不引 kern 头，
 * 所以两个构建（内核 / host 单测）都能直接用。 */
#include "A650IrqShared.h"
/* 插件槽 VA 的编译期守卫（下面 kPluginSlotSpecs 的 static_assert 要用 kL3Slots）：
 * 13 槽共 2048 MiB 的插件窗必须装得进页表池的 2 MiB L3 槽位。 */
#include "A650SmmuPageTable.h"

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
#endif
#include "A650ServiceState.h"
#include "A650Diag.h"
#include "AGXDeviceUserClient.h"
#endif

namespace dagu_gpu {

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

extern "C" void proc_name(int pid, void *buf, int size);

/* 多客户端插件槽位表（对齐 SM8250_UniXNU-tb371fc：单 CB0/TTBR0 + 驱动侧划窗隔离）。
 * 13 槽在 32 位 4 GiB GPU VA 内刚好铺满 0x80000000..0x1_00000000（= 32-bit L1[2]/L1[3]，
 * 避开内核/自检低地址窗）：
 *   slot 0     : 0x80000000 + 512 MiB → 0x80000000..0xA0000000（backboardd 优先）
 *   slot 1..12 : 各 128 MiB，0xA0000000 连续排到 0xF8000000，末槽止于 0x1_00000000
 * 总插件 VA = 512 + 12*128 = 2048 MiB = 1024 张 2 MiB L3 表。 */
namespace {
struct PluginSlotSpec {
    UINT64 vaStart;
    UINT64 vaSize;
};
constexpr PluginSlotSpec kPluginSlotSpecs[kMaxPluginClients] = {
    { 0x80000000ull, 512ull << 20 }, /* slot  0: 512 MiB (preferred for backboardd) */
    { 0xA0000000ull, 128ull << 20 }, /* slot  1: 128 MiB */
    { 0xA8000000ull, 128ull << 20 }, /* slot  2: 128 MiB */
    { 0xB0000000ull, 128ull << 20 }, /* slot  3: 128 MiB */
    { 0xB8000000ull, 128ull << 20 }, /* slot  4: 128 MiB */
    { 0xC0000000ull, 128ull << 20 }, /* slot  5: 128 MiB */
    { 0xC8000000ull, 128ull << 20 }, /* slot  6: 128 MiB */
    { 0xD0000000ull, 128ull << 20 }, /* slot  7: 128 MiB */
    { 0xD8000000ull, 128ull << 20 }, /* slot  8: 128 MiB */
    { 0xE0000000ull, 128ull << 20 }, /* slot  9: 128 MiB */
    { 0xE8000000ull, 128ull << 20 }, /* slot 10: 128 MiB */
    { 0xF0000000ull, 128ull << 20 }, /* slot 11: 128 MiB */
    { 0xF8000000ull, 128ull << 20 }, /* slot 12: 128 MiB → 止于 0x1_00000000 */
};

/* 编译期守卫（改动任一侧都会在这里断掉，而不是真机上跑出“槽位没覆盖/越界”）：
 *  1) 表必须**完整补满** kMaxPluginClients 项（不靠隐式零初始化），否则 vaSize==0 的槽位
 *     会拿到 0 长度窗口；
 *  2) 每项非零、2 MiB 对齐、严格从 0x80000000 连续排布（无洞无重叠），收在 4 GiB；
 *  3) 插件窗总 VA 必须是 2048 MiB，且换算成 2 MiB 块数装得进 A650SmmuPageTable::kL3Slots。 */
constexpr bool PluginSlotSpecsValid(UINT32 i, UINT64 expect)
{
    return (i == kMaxPluginClients)
               ? (expect == 0x100000000ull)
               : (kPluginSlotSpecs[i].vaSize != 0 &&
                  kPluginSlotSpecs[i].vaStart == expect &&
                  (kPluginSlotSpecs[i].vaStart & 0x1fffffull) == 0 &&
                  (kPluginSlotSpecs[i].vaSize & 0x1fffffull) == 0 &&
                  PluginSlotSpecsValid(i + 1, expect + kPluginSlotSpecs[i].vaSize));
}
constexpr UINT64 PluginSlotSpecsTotal(UINT32 i)
{
    return (i == kMaxPluginClients) ? 0ull
                                    : (UINT64)kPluginSlotSpecs[i].vaSize + PluginSlotSpecsTotal(i + 1);
}
static_assert(sizeof(kPluginSlotSpecs) / sizeof(kPluginSlotSpecs[0]) == kMaxPluginClients,
              "kPluginSlotSpecs must be fully populated for every kMaxPluginClients slot");
static_assert((UINT32)kMaxPluginClients == 13u,
              "13 slots: 512 MiB + 12 x 128 MiB = 2048 MiB of plugin VA in 0x80000000..0x1_00000000");
static_assert(PluginSlotSpecsValid(0, 0x80000000ull),
              "plugin slot specs must be non-zero, 2 MiB aligned, gap-free/overlap-free, end at 4 GiB");
static_assert(PluginSlotSpecsTotal(0) == (2048ull << 20),
              "plugin VA total must be 2048 MiB (512 MiB + 12 x 128 MiB)");
static_assert((PluginSlotSpecsTotal(0) >> 21) <= (UINT64)A650SmmuPageTable::kL3Slots,
              "plugin VA needs more 2 MiB L3 tables than A650SmmuPageTable::kL3Slots provides");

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
 * **锁外**逐行打印占槽者。每行固定格式、长度可控（≤ ~70 字符），13 槽全忙时恰好 13 行，
 * 绝不会被日志行缓冲截断；只在错误路径出现。 */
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
    /* 槽 0 是 backboardd 专属：非 backboardd 客户端在槽 1..12 用尽时会被拒，
     * 这里的 free 计数要把“槽 0 空着但不可用”与“13 槽真满”分开看。 */
    LOG_ERROR(TAG_GPU, GPU_PUBLISH,
              "plugin slot holders: %u/%u in use (slot0 reserved for backboardd)\n",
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
    const bool isBackboard = comm && (__builtin_strcmp(comm, "backboardd") == 0);
    IOLock *const lock = PluginSlotLock();
    if (lock) IOLockLock(lock);
    UINT32 chosen = kNoPluginSlot;
    if (isBackboard && !gPluginSlotInUse[0]) {
        chosen = 0;
    } else {
        for (UINT32 i = 1; i < kMaxPluginClients; ++i) {
            if (!gPluginSlotInUse[i]) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen != kNoPluginSlot) {
        const PluginSlotSpec &spec = kPluginSlotSpecs[chosen];
        /* 硬防线：哪怕 static_assert 因构建方式没跑到，也绝不发 0 长度/非对齐窗口。 */
        if (spec.vaSize == 0 || (spec.vaStart & 0x1fffffull) != 0) {
            LOG_ERROR(TAG_GPU, GPU_PUBLISH,
                      "plugin slot %u has an empty/unaligned spec (va=0x%llx+0x%llx): refusing\n",
                      chosen, (unsigned long long)spec.vaStart,
                      (unsigned long long)spec.vaSize);
            if (lock) IOLockUnlock(lock);
            return false;
        }
        gPluginSlotInUse[chosen] = true;
        PluginSlotDiag &diag = gPluginSlotDiag[chosen];
        diag.pid = pid;
        CopyPluginComm(diag.comm, (UINT32)sizeof(diag.comm), comm);
        diag.va_peak_bytes = 0;
        *outSlot = chosen;
        *outVaStart = spec.vaStart;
        *outVaSize = spec.vaSize;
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
        client->setPluginSlot(slot, vaStart, vaSize);
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
            "=== IOServiceOpen: AGXDeviceUserClient (type=0x%x pid=%d comm=%s slot=%u va=0x%llx+0x%llx) ===\n",
            type, attemptPid, comm[0] ? comm : "-", slot,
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
    /* IB 数据先排空到内存，再让 CP 看到 ring（顺序反了会取到旧 IB）。
     * host 构建是 x86，没有 dsb sy，故只在内核构建里加。 */
#ifdef DAGU_GPU_KERNEL
    __asm__ __volatile__("dsb sy" ::: "memory");
#endif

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

Result PublishAccelerator(GpuDevice *device)
{
#ifdef DAGU_GPU_KERNEL
    if (!device) return Result::Argument;
    if (gService) return Result::Ok;   /* 幂等 */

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
                agx->setProperty("MetalPluginName", "NativeAdrenoMetal");
                agx->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
                agx->setProperty("NativeSandboxGrantProcess",
                                 "backboardd,SpringBoard,MobileSafari,com.apple.WebKit,InputUI,MobileSlideShow,"
                                 "Preferences,iconservicesagen,PosterBoard,PridePosterExten,CollectionsPoste,"
                                 "AegirPoster,KaleidoscopePost,PhotosPosterProv,UnityPosterExten,GradientPosterEx,"
                                 "EmojiPosterExten,WidgetRenderer_D,MTLCompilerServi,chronod,"
                                 "PhotosUIService,Spotlight,MobileNotes,MobileTimer,MobileCal,Weather,Files,Maps,"
                                 "Books,Music,Tips,Reminders,Contacts,Shortcuts");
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
    /* 把我们的 user client 创建逻辑交给加速器类：它 open 进来后照样得到
     * AGXDeviceUserClient（16 方法 ABI），而不是走 Apple 的默认实现。 */
    if (&dagu_accelerator_set_new_user_client) {
        dagu_accelerator_set_new_user_client(reinterpret_cast<void *>(&MakeUserClient));
    }

    gDevice = device;
    if (device->Smmu() && gArena.Init(device->Smmu()) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "bo arena init failed\n");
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
     *  - SubmitManifest(19) / SurfaceGen(20) 仍未实现，**不宣告**。 */
    gInfo.params.flags = abi::kParamsHostImport | abi::kParamsOwnedCoherent;
    gInfo.params.max_bo_bytes = 1ull << A650BoArena::kMaxBoShift;
    /* chip_id 必须是硬件/DTS 的 ADRENO_CHIPID，而不是 freedreno 设备表的编码：
     * SM8250 的 qcom,chipid = 0x06050002（参考实现 A650Gmu.h:21 注释 "DTS qcom,chipid"；
     * kgsl 把该值原样上报给用户态，adreno.c:2597-2600）。
     * 本装置的 GPU 节点仍未启用、仓内也没有 qcom,chipid（dts/dagu.dts:101-116），
     * 硬件值取自同 SoC 参考实测
     * （GpuProbe.cpp:1041、1047）。Turnip 只用高 3 字节算 gpu_id
     * （tu_knl_darwin.cc:2595-2598）⇒ 650，与 Mesa 表项 GPUId(650) 的
     * 0x060500ff（freedreno_dev_info.py:75，低字节 0xff 是 patch 通配位）按 gpu_id
     * 匹配（freedreno_dev_info.c:28-31），因此换值不会失配。 */
    gInfo.info.chip_id = 0x06050002u;            /* ADRENO_CHIPID（DTS qcom,chipid） */
    /* GMEM 1152 KiB = 0x120000：vendor adreno-gpulist.h:1228 的 a650 组
     * .gmem_size = SZ_1M + SZ_128K（注释 verified 1152kB；a650v2 同值 :1257），
     * kgsl 原样上报（adreno.c:2600）；Mesa 设备表不含 gmem_size，由内核查询
     * （tu_knl_drm_msm.cc:64-76）。a620 组才是 512K（adreno-gpulist.h:1062）。 */
    gInfo.info.gmem_bytes = 0x120000u;
    gInfo.info.gmem_base = 0;
    /* hw_init 写 UCHE_TRAP_BASE = 0x0001fffffffff000（adreno_a6xx.c:446-447；
     * 参考实现 GpuProbe.cpp:645），Turnip 直接消费（tu_knl_darwin.cc:2605），
     * kgsl 后端读不到时也用同一常量兜底（tu_knl_kgsl.cc:1828-1832）。 */
    gInfo.info.uche_trap_base = 0x1fffffffff000ull;
    /* va_start/va_size 必须是我们真正允许映射的 BO 窗口：官方插件第一次 BoMap
     * 就拿它当基址，填 0 会让它把 BO 映到 0 地址。 */
    gInfo.info.va_start = A650BoArena::WindowStart();
    gInfo.info.va_size = A650BoArena::WindowBytes();
    /* Mesa freedreno A650 表项：highest_bank_bit = 16（freedreno_devices.py:531）。
     * A650 条目没有覆盖 ubwc_swizzle / macrotile_mode，继承 A6xxGPUInfo 的构造默认
     * （freedreno_dev_info.py:138-139）：ubwc_swizzle = 0x6、macrotile_mode = 1。
     * 同 SoC 参考实测一致（GpuProbe.cpp:1047-1048）；Mesa 的 kgsl 后端对 UBWC 4.0
     * 也是 swizzle 0x6 + 八通道（tu_knl_kgsl.cc:1903-1907）。 */
    gInfo.info.highest_bank_bit = 16;
    gInfo.info.ubwc_swizzle = 6;                 /* level1 不置位，level2|level3 */
    gInfo.info.macrotile_mode = 1;               /* 1 = 八通道 */
    gInfo.info.ubwc_version = 0;                 /* Turnip 后端不消费该字段（tu_knl_darwin.cc:2626-2629 只用前三个） */
    gInfo.info.flags = abi::kDeviceClientIova;   /* 客户端自己选 BO 地址（BoMap 的 iova） */
    gInfo.info.reserved = 0;

    service->registerService();
    gService = service;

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
    const UINT32 perf = (d.perf_index >= 1u && d.perf_index <= 7u) ? d.perf_index : 7u;
    if (req_mhz && perf < d.gfx_count) {
        *req_mhz = d.gfx[perf].freq_khz / 1000u;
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
