/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Service.cpp - A650 的 IOKit 门面（空壳）。
 *
 * 对应官方：NativeAdrenoService.cpp
 *   类 NativeAdrenoGpuService : IOService（NativeAdrenoService.cpp:60）
 *   start :207 / stop :541 / newUserClient :546 / probe :200
 *   结构依据：plans/GPU/ADRENO650-DESIGN.md §1.3、§2（9 段启动流程）
 *
 * 当前状态：**纯空壳**。本文件不打桩任何硬件动作：
 *   - 不解析 provider 的 DT reg，不 IODeviceMemory::map，不 attach 中断；
 *   - 不调 A650 kit（A650Gmu*），不碰 package/A650；
 *   - start() 直接返回 false，因此 IOKit 不会把设备发布出去，
 *     也就不会出现"设备在册但无法执行"的中间态。
 *   每个函数只做两件事：打一行 DAGU-ADRENO 日志，返回失败。
 *
 * 下一步（按 M0→M7 阶梯，plans/GPU/IMPLEMENTATION.md §四）：
 *   1. 先只做 M1：在 start 里打印 provider 属性，仍然不读寄存器；
 *   2. 再按 DESIGN §2 的 9 段，逐段接 NativeAdrenoBoard 等价物（窗口映射）、
 *      GMU context、固件校验、coldstart、ring/fence/SQE、CP init、IRQ、发布；
 *   3. 每段单独一档 dagu-adreno=<level>，每档单独一张镜像
 *      （plans/GPU/IMPLEMENTATION.md §八：写操作一次只放一档）。
 *   现有 M1 骨架在 package/A650/DaguA650Platform.cpp 的 DaguAdrenoService，
 *   与本类并存；本类接管时把它整体搬过来。
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>

class Adreno650GpuService : public IOService {
	OSDeclareDefaultStructors(Adreno650GpuService)

public:
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(Adreno650GpuService, IOService)

/* 官方版本靠 compatible 里的 "qcom,adreno" 命中（NativeAdrenoService.cpp:105），
 * 命中给 score 1000（:204）。空壳不做匹配，直接不认领。 */
IOService *
Adreno650GpuService::probe(IOService *provider, SInt32 *score)
{
	IOLog("DAGU-ADRENO: service: probe provider=%p score=%p (shell, no match)\n",
	      provider, score);
	return NULL;
}

/* 官方 start 共 9 段、同步无重试（NativeAdrenoService.cpp:207-535）。
 * 空壳只打一行：不 IODeviceMemory::map、不读寄存器、不调 kit。
 * 注意：这里**故意**不调用 IOService::start(provider)——不 start 就不会被发布。 */
bool
Adreno650GpuService::start(IOService *provider)
{
	IOLog("DAGU-ADRENO: service: start provider=%p (shell: 9 stages not implemented, refusing to publish)\n",
	      provider);
	return false;
}

/* 官方 stop 只释放两张 map，不跑硬件 teardown（NativeAdrenoService.cpp:541-544）。 */
void
Adreno650GpuService::stop(IOService *provider)
{
	IOLog("DAGU-ADRENO: service: stop provider=%p (shell, nothing to release)\n", provider);
}

/* 官方在 core_ready_ 为假时直接 kIOReturnNotReady（NativeAdrenoService.cpp:549）。 */
IOReturn
Adreno650GpuService::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler)
{
	IOLog("DAGU-ADRENO: service: newUserClient type=%u owner=%p (shell, no ABI)\n",
	      (unsigned)type, (void *)owningTask);
	return kIOReturnUnsupported;
}
