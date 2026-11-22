/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Vm.cpp - GPU 虚拟地址空间（空壳）。
 *
 * 对应官方：NativeAdrenoVm.cpp（854 行）/ NativeAdrenoVm.h（DESIGN §1.3）
 *   attach :143（收 ArmSmmu4KIo* + ArmSmmu4KContextConfig*，自己**不写页表**）
 *   detach :172 / map :363 / unmap :435 / preflight :266 / describe :492
 *   findAddress :233 / invalidateAsid :223 / invalidateTlb :505 / sync :551
 *   现成的 IOVA 布局参考 NativeAdrenoGpuContext.h:17-32（SQE 0x100000、ring 0x200000、
 *   memptrs 0x300000、pwrup 0x301000、scratch 0x302000、client VA 从 0x100000000 起）。
 *   注意这组常量是 A740 专属，A650 是否照用要先看 DTS/iommu 口径，见 DESIGN §3.8 第 8 条。
 *
 * 当前状态：**纯空壳**。不建页表、不写 TTBR、不做 ASID、不做 TLB 失效、
 * 不映射任何 BO；map/unmap 全部返回 kIOReturnUnsupported。
 *
 * 下一步：先补 GMU/GPU 两个 SMMU context 的承载字段（DESIGN §3.8 第 8 条：
 * A650 现状 iova == physical，等价于没有地址翻译），再让 attach 收
 * ArmSmmu4K 的 Io/Config。在那之前 map 成功也没有意义——设备看到的是物理地址。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

struct Adreno650ArmSmmu4KIo;
struct Adreno650ArmSmmu4KContextConfig;
struct Adreno650Memory;

class Adreno650Vm final {
	Adreno650ArmSmmu4KIo *smmu_ = nullptr;
	Adreno650ArmSmmu4KContextConfig *config_ = nullptr;
	uint32_t asid_ = 0;
	bool attached_ = false;

public:
	IOReturn attach(Adreno650ArmSmmu4KIo *io, Adreno650ArmSmmu4KContextConfig *config);
	IOReturn detach();
	IOReturn map(Adreno650Memory *mem, uint64_t iova, uint32_t flags, uint32_t permissions,
	             void **out_mapping);
	IOReturn unmap(Adreno650Memory *mem);
	IOReturn preflight(Adreno650Memory *mem, uint64_t iova, uint32_t flags);
	IOReturn describe(Adreno650Memory *mem, void *out, size_t bytes);
	IOReturn findAddress(const Adreno650Memory *mem, uint64_t *iova_out);
	IOReturn invalidateAsid(uint32_t asid);
	IOReturn invalidateTlb();
	IOReturn sync(Adreno650Memory *mem, uint64_t offset, size_t bytes, int to_device);
	IOReturn peekWords(uint64_t iova, uint32_t *out, size_t words);
};

IOReturn
Adreno650Vm::attach(Adreno650ArmSmmu4KIo *io, Adreno650ArmSmmu4KContextConfig *config)
{
	IOLog("DAGU-ADRENO: vm: attach smmu=%p config=%p (shell, no page tables)\n",
	      (void *)io, (void *)config);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::detach()
{
	IOLog("DAGU-ADRENO: vm: detach attached=%u (shell)\n", (unsigned)attached_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::map(Adreno650Memory *mem, uint64_t iova, uint32_t flags, uint32_t permissions,
                 void **out_mapping)
{
	IOLog("DAGU-ADRENO: vm: map mem=%p iova=0x%llx flags=0x%x perms=0x%x (shell)\n",
	      (void *)mem, (unsigned long long)iova, (unsigned)flags, (unsigned)permissions);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::unmap(Adreno650Memory *mem)
{
	IOLog("DAGU-ADRENO: vm: unmap mem=%p (shell)\n", (void *)mem);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::preflight(Adreno650Memory *mem, uint64_t iova, uint32_t flags)
{
	IOLog("DAGU-ADRENO: vm: preflight mem=%p iova=0x%llx flags=0x%x (shell)\n",
	      (void *)mem, (unsigned long long)iova, (unsigned)flags);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::describe(Adreno650Memory *mem, void *out, size_t bytes)
{
	IOLog("DAGU-ADRENO: vm: describe mem=%p out=%p bytes=%u (shell)\n",
	      (void *)mem, out, (unsigned)bytes);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::findAddress(const Adreno650Memory *mem, uint64_t *iova_out)
{
	IOLog("DAGU-ADRENO: vm: findAddress mem=%p out=%p (shell)\n",
	      (const void *)mem, (void *)iova_out);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::invalidateAsid(uint32_t asid)
{
	IOLog("DAGU-ADRENO: vm: invalidateAsid asid=%u (shell, no TLB op)\n", (unsigned)asid);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::invalidateTlb()
{
	IOLog("DAGU-ADRENO: vm: invalidateTlb (shell, no TLB op)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::sync(Adreno650Memory *mem, uint64_t offset, size_t bytes, int to_device)
{
	IOLog("DAGU-ADRENO: vm: sync mem=%p off=0x%llx bytes=%u to_device=%d (shell)\n",
	      (void *)mem, (unsigned long long)offset, (unsigned)bytes, to_device);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Vm::peekWords(uint64_t iova, uint32_t *out, size_t words)
{
	IOLog("DAGU-ADRENO: vm: peekWords iova=0x%llx out=%p words=%u (shell)\n",
	      (unsigned long long)iova, (void *)out, (unsigned)words);
	return kIOReturnUnsupported;
}
