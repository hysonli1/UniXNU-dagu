/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Submit.cpp - 提交 / fence / 挂死恢复（空壳）。
 *
 * 对应官方：NativeAdrenoSubmit.cpp（1230 行）/ NativeAdrenoSubmit.h（DESIGN §1.3）
 *   attach :263 / useVm :289 / forgetVm :302 / submit :561,566 / observeFence :776
 *   wait :983 / waitAll :1023 / waitRange :1034 / retireCompleted :1045
 *   hangCheck :1076 / recover :1114 / poison :242 / detach :542 / snapshot :907
 *   无 IOKit 依赖：官方只写 native_adreno_* 静态数组与 gpuTraceEvent（:527,762,502）。
 *
 * 当前状态：**纯空壳**。没有 outstanding 队列、没有 fence 观察、没有看门狗、
 * 没有恢复路径；所有入口打一行 DAGU-ADRENO 日志后返回 kIOReturnUnsupported，
 * 不解除任何 fence，也不消费 ring 名额。
 *
 * 为什么空壳也必须"全部失败"：提交层一旦假装成功，前端会以为 fence 会推进，
 * 而实际没有 CP 在跑（Adreno650CpInit 还是空壳），最终是超时而不是报错。
 *
 * 下一步：ring + CP init 通了以后，先只做 attach/useVm/submit 三件，
 * fence 观察走 Adreno650Ring::observeFence；hangCheck/recover 留到最后单独一档
 * （恢复路径写错比不写更危险）。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <stddef.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

struct Adreno650Vm;
struct Adreno650Ring;

class Adreno650Submit final {
	Adreno650Vm *vm_ = nullptr;
	Adreno650Ring *ring_ = nullptr;
	bool attached_ = false;
	bool poisoned_ = false;

public:
	IOReturn attach(Adreno650Vm *vm, Adreno650Ring *ring);
	IOReturn useVm(Adreno650Vm *vm);
	IOReturn forgetVm(Adreno650Vm *vm);
	IOReturn submit(const void *job, uint32_t *fence_out);
	IOReturn observeFence(uint32_t *observed);
	IOReturn wait(uint32_t fence_value, uint32_t timeout_ms);
	IOReturn waitAll(uint32_t timeout_ms);
	IOReturn retireCompleted(uint32_t *retired);
	IOReturn hangCheck();
	IOReturn recover(const void *reason);
	IOReturn snapshot(void *out, size_t bytes);
	IOReturn poison();
	IOReturn detach();
};

IOReturn
Adreno650Submit::attach(Adreno650Vm *vm, Adreno650Ring *ring)
{
	IOLog("DAGU-ADRENO: submit: attach vm=%p ring=%p (shell)\n", (void *)vm, (void *)ring);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::useVm(Adreno650Vm *vm)
{
	IOLog("DAGU-ADRENO: submit: useVm vm=%p (shell)\n", (void *)vm);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::forgetVm(Adreno650Vm *vm)
{
	IOLog("DAGU-ADRENO: submit: forgetVm vm=%p (shell)\n", (void *)vm);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::submit(const void *job, uint32_t *fence_out)
{
	IOLog("DAGU-ADRENO: submit: submit job=%p fence_out=%p (shell, nothing queued)\n",
	      job, (void *)fence_out);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::observeFence(uint32_t *observed)
{
	IOLog("DAGU-ADRENO: submit: observeFence out=%p (shell)\n", (void *)observed);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::wait(uint32_t fence_value, uint32_t timeout_ms)
{
	IOLog("DAGU-ADRENO: submit: wait fence=%u timeout_ms=%u (shell, no spin)\n",
	      (unsigned)fence_value, (unsigned)timeout_ms);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::waitAll(uint32_t timeout_ms)
{
	IOLog("DAGU-ADRENO: submit: waitAll timeout_ms=%u (shell)\n", (unsigned)timeout_ms);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::retireCompleted(uint32_t *retired)
{
	IOLog("DAGU-ADRENO: submit: retireCompleted out=%p (shell)\n", (void *)retired);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::hangCheck()
{
	IOLog("DAGU-ADRENO: submit: hangCheck attached=%u (shell)\n", (unsigned)attached_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::recover(const void *reason)
{
	IOLog("DAGU-ADRENO: submit: recover reason=%p (shell, no reset path)\n", reason);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::snapshot(void *out, size_t bytes)
{
	IOLog("DAGU-ADRENO: submit: snapshot out=%p bytes=%u (shell)\n",
	      out, (unsigned)bytes);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::poison()
{
	IOLog("DAGU-ADRENO: submit: poison poisoned=%u (shell)\n", (unsigned)poisoned_);
	return kIOReturnUnsupported;
}

IOReturn
Adreno650Submit::detach()
{
	IOLog("DAGU-ADRENO: submit: detach (shell)\n");
	return kIOReturnUnsupported;
}
