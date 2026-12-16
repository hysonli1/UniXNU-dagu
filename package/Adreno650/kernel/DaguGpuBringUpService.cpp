/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * GPU 启动的 IOKit 承载服务（GPU ↔ 存储解耦 P1）。
 *
 * P0 已经把 UFS 对 GPU 的符号依赖收敛成一个中性钩子；但那时 GPU 启动仍然
 * **跑在 UFS 的初始化线程里**——什么时候初始化 GPU 由存储驱动决定，这层耦合
 * 依然存在（也解释了历史上"GPU 探针在 pid 1 之前跑"那类时序问题）。
 *
 * 本文件把执行时机交给 **board glue**，且全程单线程：
 *   1. 中性钩子 `dagu_platform_late_init()` 只做**登记**（把本类挂到
 *      IOResources 上），不碰 GPU 硬件，也不拉起任何线程；
 *   2. IOKit 匹配到后调用 `start()`；`start()` 只做日志掩码/boot-arg 初始化就立刻
 *      返回（不再起 bring-up 线程）；
 *   3. GPU 真正启动由显示晚期探针在**最后一步**同步调 `dagu_gpu_late_start()`：那一刻
 *      KeyStore / Backlight / Touch / SensorHid 的 preModLoad/postModLoad 全部结束，
 *      GPU 自己的 IOGPUFamily / AGXAccelerator staging 也在同一线程上顺序完成。
 *
 * 为什么必须这么串行（v13 实测死锁）：`OSKextLoadKextWithIdentifier()` 全程持全局
 * `sKextLock`，再在 `OSRuntimeInitializeCPP` 里调 `OSMetaClass::preModLoad()` 去拿
 * `sStalledClassesLock`；而直接调 `preModLoad()` 的线程是先拿 `sStalledClassesLock`、
 * 再在 `postModLoad()` 里拿 `sKextLock`。两边反向，一旦并发就是 AB-BA：`sKextLock` 永久
 * 卡死，全局 `IOService::doServiceMatch` 冻结，NativeUfs 的 IOMedia 永远 busy=1 matched=0。
 *
 * 这样 UFS 只负责"触发一次登记"，显示探针决定 GPU 何时初始化，而两者之间没有任何并发
 * preModLoad/OSKextLoad 竞争。
 */

#include "GpuTypes.h"

#ifdef DAGU_GPU_KERNEL

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
/* 不再需要 kern/thread.h：bring-up 不再跑在自己的内核线程上（见文件头与 dagu_gpu_late_start）。 */
#include "DebugUtil/DebugUtil.h"

extern "C" {
/* DaguGpuEntry.cpp：唯一生产 GPU 启动入口（按 dagu-gpu-start=1 门控）。 */
INT32 dagu_gpu_start_run(void);
/* 平台晚期初始化入口（由 XNU dagu-board-bsd-init.patch -> DaguBoardInit L3 gpu_bringup 触发）。 */
void dagu_platform_late_init(void);
}

/* 线程入口已删除（原 daguGpuStartThread）：GPU bring-up 现在是显示晚期探针末尾的同步调用
 * （dagu_gpu_late_start），与全部 preModLoad/postModLoad 调用者共用一条执行序列。实测
 * bring-up ~84 ms，同步执行对启动路径可以忽略；用线程换来的只有 sKextLock / sStalledClassesLock
 * 的 AB-BA 死锁。 */

class DaguGpuBringUpService final : public IOService {
    OSDeclareDefaultStructors(DaguGpuBringUpService)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(DaguGpuBringUpService, IOService)

bool DaguGpuBringUpService::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    DebugUtil::SetMasks(TAG_GPU, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_GPU, MASK_ALL);
    /* 这里**不再**启动 GPU：既不在匹配栈上碰硬件，也不拉起 bring-up 线程。
     * `dagu-gpu-start` 门控、幂等门和真正启动都搬到了 dagu_gpu_late_start()，由显示晚期
     * 探针在末尾同步调用——只有那一刻才保证所有 preModLoad/postModLoad 都已结束。
     * 本函数存在的意义是让 IOKit 侧仍能匹配到这个服务（登记/诊断），因此立刻返回 true。 */
    LOG_DEBUG(TAG_GPU, GPU_PUBLISH,
              "DaguGpuBringUpService::start(provider=%s) -> deferred to dagu_gpu_late_start()\n",
              provider && provider->getName() ? provider->getName() : "-");
    return true;
}

void DaguGpuBringUpService::stop(IOService *provider)
{
    LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "DaguGpuBringUpService::stop()\n");
    IOService::stop(provider);
}

/* 登记：把本类挂到 IOResources 下，让 IOKit 自己去匹配/启动。
 * 多次调用是安全的（第一次成功登记后 IOCatalogue 里已有同名条目）。 */
extern "C" void dagu_platform_late_init(void)
{
    static bool registered = false;
    if (registered) return;
    DebugUtil::SetMasks(TAG_GPU, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_GPU, MASK_ALL);

    /* 这里只登记到 IOCatalogue；不需要 IOResources 实例（内核初始化阶段它可能还不存在，
     * 而 addDrivers 只依赖 catalogue 本身）。 */
    if (!gIOCatalogue) {
        LOG_ERROR(TAG_GPU, GPU_PUBLISH, "DaguGpuBringUpService: no IOCatalogue\n");
        return;
    }

    OSDictionary *personality = OSDictionary::withCapacity(4);
    if (!personality) return;
    OSString *cls = OSString::withCString("DaguGpuBringUpService");
    OSString *providerClass = OSString::withCString("IOResources");
    OSNumber *score = OSNumber::withNumber(1000ULL, 32);
    if (cls) personality->setObject("IOClass", cls);
    if (providerClass) personality->setObject("IOProviderClass", providerClass);
    if (score) personality->setObject("IOProbeScore", score);

    OSArray *list = OSArray::withCapacity(1);
    bool ok = false;
    if (list) {
        list->setObject(personality);
        ok = gIOCatalogue != nullptr && gIOCatalogue->addDrivers(list);
    }
    if (cls) cls->release();
    if (providerClass) providerClass->release();
    if (score) score->release();
    if (list) list->release();
    personality->release();

    registered = ok;
    LOG_INFO(TAG_GPU, GPU_PUBLISH,
             "DaguGpuBringUpService registered=%d — GPU bring-up now runs at the end of the display late probe\n",
             (int)ok);
}

/* 显示晚期探针的最后一步（Display/DaguDisplayGlue.cpp 以弱符号引用）：
 * **同步**跑完 GPU bring-up。这里是唯一的生产启动入口。
 *
 * 顺序保证（这就是整个修复）：调用点是 `native_legacy_display_late_probe()` 的末尾，
 * 此时 KeyStore / Backlight / Touch / SensorHid 的 preModLoad/postModLoad 已逐个结束，
 * 本函数里的 OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily") 与
 * AGXAccelerator 的 preModLoad/postModLoad 也在**同一条线程**上顺序发生——全程零并发，
 * 不可能出现持锁方向相反的 AB-BA。
 *
 * `dagu-gpu-start=1` 与原来一致（原语义不变），幂等门防止重复调用再跑一遍硬件。 */
extern "C" VOID dagu_gpu_late_start(VOID)
{
    INT32 enabled = 0;
    if (!PE_parse_boot_argn("dagu-gpu-start", &enabled, sizeof(enabled)) || enabled != 1) return;
    static UINT8 started = 0;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL) != 0) return;
    LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "dagu_gpu_late_start: GPU bring-up (synchronous, serialized)\n");
    (VOID)dagu_gpu_start_run();
}

#else /* host */

extern "C" void dagu_platform_late_init(void) {}
extern "C" VOID dagu_gpu_late_start(VOID) {}

#endif
