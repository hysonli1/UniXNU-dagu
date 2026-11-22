/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650CpInit.cpp - CP 初始化（空壳）。
 *
 * 对应官方：NativeAdrenoCpInit.cpp（62 行）/ NativeAdrenoCpInit.h
 *   `NativeAdrenoCpInit::run` :29-61，先写 CP_SQE_INSTR_BASE（:43-44，读回核对 :41-42），
 *   再发 CP_THREAD_CONTROL（:47）与 CP_ME_INIT 0x48（:48），最后 ring->submit :58。
 *   调用点在 NativeAdrenoService.cpp:488（DESIGN §2.9 第 49 步）。
 *
 * 当前状态：**纯空壳**。不写 CP_SQE_INSTR_BASE、不读回、不往 ring 里塞包、
 * 不分配任何内存；只把常量和契约摆出来。
 *
 * 下一步：需要先有 (a) SQE 微码 a650_sqe.fw 已加载到 sqe_iova（VENDOR-A650.md:490，
 * 注意读入时丢掉前 4 字节），(b) power-up 寄存器列表已建好并发布到设备
 * （VENDOR-A650.md §3.2.1 hwcg / NativeAdrenoPwrupRegs.h 的 A650 等价物尚未生成），
 * (c) ring 能 submit。三者齐了再按官方顺序落实现。
 */

#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

/*
 * PM4 包常量（来源：官方 NativeAdrenoCpInit.cpp:5-22 的注释与 enum；
 * 与 DESIGN §3.8 第 15 条一致）。
 *   CP_THREAD_CONTROL  = PM4 type-7 opcode 0x17，bit 27 = CONCURRENT_BIN_DISABLE
 *   CP_ME_INIT         = PM4 type-7 opcode 0x48，带 7 个 payload dword（共 8 dword 的包）
 *   一次 CP 初始化共 10 个 dword：CP_THREAD_CONTROL 包 2 个 + CP_ME_INIT 包 8 个
 *   CP_SQE_INSTR_BASE  = a6xx..a7xx 的 64 位寄存器，dword 偏移 0x0830（低/高字各一）
 */
enum : uint32_t {
	Adreno650CpSqeInstrBase   = 0x0830u,  /* 官方 NativeAdrenoCpInit.cpp:15 */
	Adreno650CpThreadControl  = 0x17u,    /* 官方 :16 —— CP_THREAD_CONTROL */
	Adreno650CpMeInit         = 0x48u,    /* 官方 :17 —— CP_ME_INIT 0x48 */
	Adreno650CpConcBinDisable = 1u << 27, /* 官方 :18 —— CONCURRENT_BIN_DISABLE */
	Adreno650CpMeInitWords    = 8u,       /* 官方 :19 —— CP_ME_INIT 包 8 个 dword */
	Adreno650CpInitWords      = 10u       /* 官方 :20 —— 两条包合计 10 个 dword */
};

/* CP_ME_INIT 的启用掩码：BIT(0)|BIT(1)|BIT(3)|BIT(6)|BIT(8)
 * = 官方 NativeAdrenoCpInit.cpp:27（DESIGN §3.8 第 19 条把这个值同时用作 IRQ 掩码，
 *   见 Adreno650Irq.cpp；两处是同一个数，不是巧合，落实现时用同一个宏）。 */
static constexpr uint32_t kAdreno650CpMeInitMask =
    (1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8);

/* 官方 NativeAdrenoCpInitConfig（NativeAdrenoCpInit.h）。 */
struct Adreno650CpInitConfig {
	uint64_t sqe_iova;
	uint64_t pwrup_reglist_iova;
	uint32_t sqe_base_programmed; /* 非 0：只读回核对，不重写 */
};

/* ring 只需两个能力（官方走 NativeAdrenoRing，空壳用函数指针解耦）。 */
struct Adreno650CpInitIo {
	void *cookie;
	int (*write32)(void *cookie, uint32_t reg, uint32_t value);
	int (*read32)(void *cookie, uint32_t reg, uint32_t *value);
	int (*submit)(void *ring_cookie, const uint32_t *words, size_t count, uint32_t *fence);
	int (*submit_unfenced)(void *ring_cookie, const uint32_t *words, size_t count);
};

class Adreno650CpInit final {
	Adreno650CpInitIo io_{};
	bool done_ = false;
	bool poisoned_ = false;

public:
	uint32_t meInitMask() const;
	IOReturn run(const Adreno650CpInitIo *io, void *ring,
	             const Adreno650CpInitConfig *config, uint32_t *fence, bool fenced);
	IOReturn poison();
};

uint32_t
Adreno650CpInit::meInitMask() const
{
	IOLog("DAGU-ADRENO: cpinit: meInitMask=0x%08x (shell, constant only)\n",
	      (unsigned)kAdreno650CpMeInitMask);
	return kAdreno650CpMeInitMask;
}

IOReturn
Adreno650CpInit::run(const Adreno650CpInitIo *io, void *ring,
                     const Adreno650CpInitConfig *config, uint32_t *fence, bool fenced)
{
	IOLog("DAGU-ADRENO: cpinit: run io=%p ring=%p cfg=%p fenced=%u (shell, no MMIO, no submit)\n",
	      (const void *)io, ring, (const void *)config, (unsigned)fenced);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650CpInit::poison()
{
	IOLog("DAGU-ADRENO: cpinit: poison done=%u (shell)\n", (unsigned)done_);
	return kIOReturnUnsupported;
}
