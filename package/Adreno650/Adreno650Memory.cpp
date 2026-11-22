/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Memory.cpp - BO 生命周期（空壳）。
 *
 * 对应官方：NativeAdrenoMemory.cpp（572 行）/ NativeAdrenoMemory.h（DESIGN §1.3）
 *   allocate :183（走 pool 或 IOBufferMemoryDescriptor）
 *   prepareSystem :254 / allocateSystem :297 / releaseSystemInto :510 / discardSystem :289
 *   importTask :361 / borrow :421 / makeWriteCombined :432 / declareSynchronized :443
 *   release :455 / holdForDevice :519 / retireAfterQuiescence :525
 *   publishForDevice :531 / acquireDeviceWrites :547 / maintainImported :561
 *   静态诊断：memoryPressure :89 / ownsAnyPage :129 / takeSegments :141 / takeRuns :158
 *   池面的纯 C 接口在 NativeAdrenoPool.cpp（native_adreno_pool_add :160 等），
 *   A650 落实现时优先照抄 Pool（无 class 方法），Memory 只是它的上层。
 *
 * 当前状态：**纯空壳**。不调 IOBufferMemoryDescriptor、不分配 DMA、不映射、
 * 不做 cache 维护；所有入口返回 kIOReturnUnsupported，取指针的返回 NULL。
 *
 * 下一步：先确定 A650 的 BO 是走 pool 还是 system 页（现状 package/A650 用
 * 连续分配 + iova == physical，见 DaguA650Platform.cpp:20-23、226），
 * 再落 allocate/prepareSystem 两件；release/retire 的引用计数留到有 VM 之后。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

struct Adreno650Vm;

class Adreno650Memory final {
	Adreno650Vm *vm_ = nullptr;
	uint64_t iova_ = 0;
	size_t bytes_ = 0;
	void *kva_ = nullptr;
	bool write_combined_ = false;
	bool synchronized_ = false;

public:
	IOReturn allocate(size_t bytes, size_t align, bool contiguous, uint32_t flags);
	IOReturn prepareSystem(size_t bytes, size_t align);
	IOReturn allocateSystem(size_t bytes);
	IOReturn importTask(void *task, uint64_t address, size_t bytes);
	IOBufferMemoryDescriptor *borrow();
	IOReturn makeWriteCombined();
	IOReturn declareSynchronized();
	IOReturn publishForDevice(size_t offset, size_t bytes, bool to_device);
	IOReturn acquireDeviceWrites(size_t offset, size_t bytes);
	IOReturn holdForDevice();
	IOReturn retireAfterQuiescence();
	IOReturn release();
	IOReturn discardSystem();
};

IOReturn
Adreno650Memory::allocate(size_t bytes, size_t align, bool contiguous, uint32_t flags)
{
	IOLog("DAGU-ADRENO: memory: allocate bytes=%u align=%u contiguous=%u flags=0x%x (shell, no DMA)\n",
	      (unsigned)bytes, (unsigned)align, (unsigned)contiguous, (unsigned)flags);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::prepareSystem(size_t bytes, size_t align)
{
	IOLog("DAGU-ADRENO: memory: prepareSystem bytes=%u align=%u (shell, no pages)\n",
	      (unsigned)bytes, (unsigned)align);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::allocateSystem(size_t bytes)
{
	IOLog("DAGU-ADRENO: memory: allocateSystem bytes=%u (shell, no pages)\n",
	      (unsigned)bytes);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::importTask(void *task, uint64_t address, size_t bytes)
{
	IOLog("DAGU-ADRENO: memory: importTask task=%p addr=0x%llx bytes=%u (shell)\n",
	      task, (unsigned long long)address, (unsigned)bytes);
	return kIOReturnUnsupported;
}

IOBufferMemoryDescriptor *
Adreno650Memory::borrow()
{
	IOLog("DAGU-ADRENO: memory: borrow (shell, no descriptor)\n");
	return NULL;
}

IOReturn
Adreno650Memory::makeWriteCombined()
{
	IOLog("DAGU-ADRENO: memory: makeWriteCombined (shell, no pmap op)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::declareSynchronized()
{
	IOLog("DAGU-ADRENO: memory: declareSynchronized (shell)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::publishForDevice(size_t offset, size_t bytes, bool to_device)
{
	IOLog("DAGU-ADRENO: memory: publishForDevice off=%u bytes=%u to_device=%u (shell)\n",
	      (unsigned)offset, (unsigned)bytes, (unsigned)to_device);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::acquireDeviceWrites(size_t offset, size_t bytes)
{
	IOLog("DAGU-ADRENO: memory: acquireDeviceWrites off=%u bytes=%u (shell)\n",
	      (unsigned)offset, (unsigned)bytes);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::holdForDevice()
{
	IOLog("DAGU-ADRENO: memory: holdForDevice bytes=%u (shell)\n", (unsigned)bytes_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::retireAfterQuiescence()
{
	IOLog("DAGU-ADRENO: memory: retireAfterQuiescence iova=0x%llx (shell)\n",
	      (unsigned long long)iova_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::release()
{
	IOLog("DAGU-ADRENO: memory: release kva=%p bytes=%u (shell, nothing owned)\n",
	      kva_, (unsigned)bytes_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Memory::discardSystem()
{
	IOLog("DAGU-ADRENO: memory: discardSystem (shell)\n");
	return kIOReturnUnsupported;
}
