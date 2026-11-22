/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Ring.cpp - CP ringbuffer + fence 时间戳（空壳）。
 *
 * 对应官方：NativeAdrenoRing.cpp / NativeAdrenoRing.h
 *   attach :312 / program :411 / writeWptr :114 / readRptr :136 / kick :168
 *   submit :564 / submitUnfenced :476 / wait :646 / observeFence :628 / idle :492
 *   detach :555 / poison :105 / fenceValue :468
 *   接口契约 NativeAdrenoRingIo（NativeAdrenoRing.h:19-31）、
 *   NativeAdrenoRingCache（:33-40）；fence_status 可选，不提供就不做 AHB fence 检查。
 *
 * 当前状态：**纯空壳**。ring 与 fence 的 CPU 映射/IOVA/DT 窗口一个都没有分配，
 * 也不写 WPTR/RPTR、不读 fence 页、不 publish cache、不注册任何东西。
 * 结构体只是把官方契约的形状摆出来，字段全为 0/nullptr。
 *
 * 下一步：先有 GPU context + 页表（NativeAdrenoVm 等价物）和一块可写内存，
 * 再按官方顺序 attach → program → submit。submit 之前必须先过 CP_ME_INIT
 * （见 Adreno650CpInit.cpp），否则 ring 里的包没有 CP 在消费。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

/* 官方 ring->平台 的回调束：读写都是 dword 寄存器号（NativeAdrenoRing.h:19-31）。 */
struct Adreno650RingIo {
	void *cookie;
	int (*write32)(void *cookie, uint32_t reg, uint32_t value);
	int (*read32)(void *cookie, uint32_t reg, uint32_t *value);
	int (*barrier)(void *cookie);
	void *fence_cookie;
	int (*fence_status)(void *cookie, int clear, uint32_t *status);
};

/* 官方 cache 维护束：publish 干净化 ring，acquire 失效 fence 页（:33-40）。 */
struct Adreno650RingCache {
	void *cookie;
	int (*publish)(void *cookie, const volatile uint32_t *words, size_t bytes);
	int (*acquire)(void *cookie, volatile uint32_t *words, size_t bytes);
};

struct Adreno650RingClock {
	void *cookie;
	uint64_t (*now_us)(void *cookie);
	int (*idle)(void *cookie);
};

class Adreno650Ring final {
	Adreno650RingIo io_{};
	Adreno650RingCache cache_{};
	volatile uint32_t *ring_ = nullptr;
	volatile uint32_t *fence_ = nullptr;
	size_t ring_bytes_ = 0;
	size_t fence_bytes_ = 0;
	uint64_t ring_iova_ = 0;
	uint64_t fence_iova_ = 0;
	uint32_t next_ = 0;
	uint32_t rptr_shadow_ = 0;
	uint32_t seqno_ = 0;
	bool attached_ = false;
	bool poisoned_ = false;

public:
	IOReturn attach(const Adreno650RingIo *io, const Adreno650RingCache *cache,
	                volatile uint32_t *ring, size_t ring_bytes,
	                volatile uint32_t *fence, size_t fence_bytes,
	                uint64_t ring_iova, uint64_t fence_iova);
	IOReturn program();
	IOReturn writeWptr(uint32_t value);
	IOReturn readRptr(uint32_t *value);
	IOReturn kick();
	IOReturn submit(const uint32_t *words, size_t count, uint32_t *fence_value);
	IOReturn submitUnfenced(const uint32_t *words, size_t count);
	IOReturn wait(uint32_t fence_value, const Adreno650RingClock *clock,
	              uint32_t timeout_ms, void *out_status);
	IOReturn observeFence(uint32_t *observed);
	IOReturn idle();
	IOReturn detach();
	IOReturn poison();
};

IOReturn
Adreno650Ring::attach(const Adreno650RingIo *io, const Adreno650RingCache *cache,
                      volatile uint32_t *ring, size_t ring_bytes,
                      volatile uint32_t *fence, size_t fence_bytes,
                      uint64_t ring_iova, uint64_t fence_iova)
{
	IOLog("DAGU-ADRENO: ring: attach io=%p cache=%p ring=%p/%u fence=%p/%u (shell)\n",
	      (const void *)io, (const void *)cache, (void *)ring, (unsigned)ring_bytes,
	      (void *)fence, (unsigned)fence_bytes);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::program()
{
	IOLog("DAGU-ADRENO: ring: program rb_base/rb_cntl/rb_rptr/rb_wptr (shell, no MMIO)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::writeWptr(uint32_t value)
{
	IOLog("DAGU-ADRENO: ring: writeWptr value=0x%08x (shell, no MMIO)\n", (unsigned)value);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::readRptr(uint32_t *value)
{
	IOLog("DAGU-ADRENO: ring: readRptr out=%p (shell, no MMIO)\n", (void *)value);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::kick()
{
	IOLog("DAGU-ADRENO: ring: kick (shell, nothing queued)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::submit(const uint32_t *words, size_t count, uint32_t *fence_value)
{
	IOLog("DAGU-ADRENO: ring: submit words=%p count=%u fence=%p (shell)\n",
	      (const void *)words, (unsigned)count, (void *)fence_value);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::submitUnfenced(const uint32_t *words, size_t count)
{
	IOLog("DAGU-ADRENO: ring: submitUnfenced words=%p count=%u (shell)\n",
	      (const void *)words, (unsigned)count);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::wait(uint32_t fence_value, const Adreno650RingClock *clock,
                    uint32_t timeout_ms, void *out_status)
{
	IOLog("DAGU-ADRENO: ring: wait fence=%u clock=%p timeout_ms=%u (shell, no spin)\n",
	      (unsigned)fence_value, (const void *)clock, (unsigned)timeout_ms);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::observeFence(uint32_t *observed)
{
	IOLog("DAGU-ADRENO: ring: observeFence out=%p (shell)\n", (void *)observed);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::idle()
{
	IOLog("DAGU-ADRENO: ring: idle (shell)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::detach()
{
	IOLog("DAGU-ADRENO: ring: detach (shell)\n");
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Ring::poison()
{
	IOLog("DAGU-ADRENO: ring: poison (shell)\n");
	return kIOReturnUnsupported;
}
