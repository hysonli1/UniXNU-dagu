/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Irq.cpp - GPU 中断解码/确认（空壳）。
 *
 * 对应官方：NativeAdrenoIrq.cpp（124 行）/ NativeAdrenoIrq.h（52 行）
 *   `NativeAdrenoIrq::attach` / `programMask` / `handle`；调用点
 *   NativeAdrenoService.cpp:496（attach）/ :497（programMask）（DESIGN §2.9 第 51-52 步）。
 *
 * 当前状态：**纯空壳**。本文件
 *   - 不调用 IOService::registerInterrupt（**一个中断都不注册**）；
 *   - 不读 RBBM_INT_0_STATUS，不写 RBBM_INT_0_MASK / RBBM_INT_CLEAR_CMD；
 *   - 没有中断源、没有 handler、没有 poison 状态机。
 * 每个函数只打一行 DAGU-ADRENO 日志后返回 kIOReturnUnsupported。
 *
 * 下一步：先把 RBBM/CP 中断寄存器的 A650 偏移核实清楚（见下面 TODO-IRQ-REG），
 * 再按官方顺序 programMask → handle → 清状态。中断必须最后由能证明
 * "清不掉就 poison"的路径接管，不能边跑边改掩码（官方 NativeAdrenoIrq.h 的注释）。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

/*
 * 启用掩码：(1<<0)|(1<<1)|(1<<3)|(1<<6)|(1<<8)。
 * 来源：官方 NativeAdrenoCpInit.cpp:27（DESIGN §3.8 第 19 条指名引用）。
 * 与 Adreno650CpInit.cpp 的 CP_ME_INIT 掩码是同一个数值，落实现时共用一个宏。
 */
static constexpr uint32_t kAdreno650IrqEnableMask =
    (1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8);

/*
 * TODO-IRQ-REG: 官方 IRQ 用的 RBBM/CP 寄存器 dword 偏移（NativeAdrenoIrq.cpp:8-14）：
 *   RBBM_INT_0_STATUS 0x0201 / RBBM_INT_CLEAR_CMD 0x0037 / RBBM_INT_0_MASK 0x0038
 *   CP_INTERRUPT_STATUS 0x0823 / CP_PROTECT_STATUS 0x0824
 * 这些来自 a6xx.xml，**不在** VENDOR-A650.md §3.2/§3.3 里，所以没有抄进
 * Adreno650HwRegs.h；实现前需按厂商 kernel 复核（不许凭这几个数字直接写）。
 */

/* 官方 NativeAdrenoIrqResult（NativeAdrenoIrq.h）：解码出的分类位 + 原始状态。 */
struct Adreno650IrqResult {
	uint32_t flags;
	uint32_t status;
	uint32_t unknown;
	uint32_t cp_status;
	uint32_t protect_status;
};

struct Adreno650IrqIo {
	void *cookie;
	int (*write32)(void *cookie, uint32_t reg, uint32_t value);
	int (*read32)(void *cookie, uint32_t reg, uint32_t *value);
};

class Adreno650Irq final {
	Adreno650IrqIo io_{};
	uint32_t mask_ = 0;
	bool attached_ = false;
	bool poisoned_ = false;

public:
	uint32_t enableMask() const;
	IOReturn attach(const Adreno650IrqIo *io);
	IOReturn programMask(uint32_t mask);
	IOReturn handle(Adreno650IrqResult *out);
	IOReturn clear(uint32_t status);
	IOReturn poison();
};

uint32_t
Adreno650Irq::enableMask() const
{
	IOLog("DAGU-ADRENO: irq: enableMask=0x%08x (shell, constant only)\n",
	      (unsigned)kAdreno650IrqEnableMask);
	return kAdreno650IrqEnableMask;
}

IOReturn
Adreno650Irq::attach(const Adreno650IrqIo *io)
{
	IOLog("DAGU-ADRENO: irq: attach io=%p (shell, no interrupt registered)\n",
	      (const void *)io);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Irq::programMask(uint32_t mask)
{
	IOLog("DAGU-ADRENO: irq: programMask 0x%08x (shell, no MMIO)\n", (unsigned)mask);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Irq::handle(Adreno650IrqResult *out)
{
	IOLog("DAGU-ADRENO: irq: handle out=%p (shell, nothing decoded)\n", (void *)out);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Irq::clear(uint32_t status)
{
	IOLog("DAGU-ADRENO: irq: clear status=0x%08x (shell, no MMIO)\n", (unsigned)status);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Irq::poison()
{
	IOLog("DAGU-ADRENO: irq: poison attached=%u (shell)\n", (unsigned)attached_);
	return kIOReturnUnsupported;
}
