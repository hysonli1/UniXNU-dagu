/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * GPU 启动的 IOKit 承载服务（GPU ↔ 存储解耦 P1）。
 *
 * P0 已经把 UFS 对 GPU 的符号依赖收敛成一个中性钩子；但那时 GPU 启动仍然
 * **跑在 UFS 的初始化线程里**——什么时候初始化 GPU 由存储驱动决定，这层耦合
 * 依然存在（也解释了历史上"GPU 探针在 pid 1 之前跑"那类时序问题）。
 *
 * 本文件把执行时机交给 IOKit：
 *   1. 中性钩子 `dagu_platform_late_init()` 只做**登记**（把本类挂到
 *      IOResources 上），不碰 GPU 硬件；
 *   2. IOKit 匹配到后调用 `start()`，真正的 bring-up 在 IOKit 的线程里跑。
 *
 * 这样 UFS 只负责"触发一次登记"，不再决定 GPU 何时、在谁的栈上初始化；
 * 将来换成别的 bootstrap（例如 XNU 侧补丁直接调用登记函数）也不需要动 GPU 代码。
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
#include "DebugUtil/DebugUtil.h"

extern "C" {
/* DaguGpuEntry.cpp：唯一生产 GPU 启动入口（按 dagu-gpu-start=1 门控）。 */
INT32 dagu_gpu_start_run(void);
/* 平台晚期初始化入口（由 XNU dagu-gpu-bringup-register.patch 触发）。 */
void dagu_platform_late_init(void);
}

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
    INT32 enabled = 0;
    if (PE_parse_boot_argn("dagu-gpu-start", &enabled, sizeof(enabled)) && enabled == 1) {
        LOG_DEBUG(TAG_GPU, GPU_PUBLISH, "DaguGpuBringUpService::start(provider=%s) -> dagu_gpu_start_run\n",
                  provider && provider->getName() ? provider->getName() : "-");
        (void)dagu_gpu_start_run();
    }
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
             "DaguGpuBringUpService registered=%d — GPU bring-up now runs in IOKit start()\n", (int)ok);
}

#else /* host */

extern "C" void dagu_platform_late_init(void) {}

#endif
