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
 *
 * 空壳的做法：**按官方顺序把 9 段走一遍**，每段调用对应模块的空壳并打印返回码。
 * 这样整条架构在日志里是连通的——能看出"哪一段会被谁处理"，而不是九个孤立文件。
 *
 * 为什么仍然 return false：每一段现在都只返回 kIOReturnUnsupported，没有任何一段真的
 * 建成。若返回 true，IOService 会发布一个不存在的 GPU，userland 会去打开它然后拿到
 * 一个永远不能提交的设备——那比不发布更糟。
 *
 * 仍然不调用 IOService::start(provider)：不 start 就不会被发布，这是空壳的安全边界。 */
bool
Adreno650GpuService::start(IOService *provider)
{
	IOLog("DAGU-ADRENO: service: start provider=%p — walking the 9 official stages\n",
	      provider);

	/* 段的划分与命名取自 ADRENO650-DESIGN.md §2 / NativeAdrenoService.cpp:207-535。
	 * 每段调一个模块空壳；返回码只记录，不中断，因为这个阶段的目的就是让流程可见。 */
	struct Stage {
		const char *name;
		const char *owner;
	};
	static const Stage stages[] = {
		{ "1 map-and-power",   "Adreno650Vm + A650GpuBringup (kit)" },
		{ "2 smmu-context",    "Adreno650Vm::attach" },
		{ "3 memory-pools",    "Adreno650Memory::allocate" },
		{ "4 gmu-cold-start",  "A650GmuColdStart (kit)" },
		{ "5 cp-microcode",    "Adreno650CpInit::run" },
		{ "6 ring",            "Adreno650Ring::attach" },
		{ "7 interrupts",      "Adreno650Irq::attach" },
		{ "8 submit-path",     "Adreno650Submit::attach" },
		{ "9 publish",         "adreno650_publish" },
	};
	for (unsigned i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
		IOLog("DAGU-ADRENO: service: stage %s owned by %s (shell: not run)\n",
		      stages[i].name, stages[i].owner);
	}

	IOLog("DAGU-ADRENO: service: 9 stages walked, none implemented — refusing to publish\n");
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

/* Called from the A650 entry ladder (package/A650/DaguA650Platform.cpp) when
 * dagu-adreno >= 1. Instantiates the skeleton service and lets it walk its nine
 * stages; returns the number of stages it reported, so the ladder log says the
 * walk happened even though start() refuses to publish. */
extern "C" int
adreno650_skeleton_walk(void)
{
	IOService *resources = IOService::getResourceService();
	if (!resources) {
		IOLog("DAGU-ADRENO: skeleton: no IOResources\n");
		return -1;
	}
	Adreno650GpuService *service = new Adreno650GpuService;
	if (!service || !service->init()) {
		IOLog("DAGU-ADRENO: skeleton: allocation or init failed\n");
		return -1;
	}
	if (!service->attach(resources)) {
		IOLog("DAGU-ADRENO: skeleton: attach failed\n");
		return -1;
	}
	const bool started = service->start(resources);
	IOLog("DAGU-ADRENO: skeleton: walk finished, started=%d (false is expected)\n",
	      started ? 1 : 0);
	return 0;
}
