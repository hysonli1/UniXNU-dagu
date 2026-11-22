/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650Publish.cpp - 前端 C 符号的发布层（空壳）。
 *
 * 对应官方：NativeAdrenoPublish.cpp（12 个 extern "C" 符号，ADRENO650-DESIGN.md §1.3）
 *   native_adreno_publish      :1379   -> adreno650_publish
 *   native_adreno_new_user_client :1102 -> adreno650_new_user_client
 *   native_adreno_gpu_interrupt   :250  -> adreno650_gpu_interrupt
 *   native_adreno_set_restart     :265  -> adreno650_set_restart
 *   native_adreno_fences          :1373 -> adreno650_fences
 *   native_adreno_fences_detail   :1359 -> adreno650_fences_detail
 *   native_adreno_preempt_stats   :1322 -> adreno650_preempt_stats
 *   native_adreno_preempt_irq     :1345 -> adreno650_preempt_irq
 *   native_adreno_now_us          :1341 -> adreno650_now_us
 *   native_adreno_note_property_read :1244 -> adreno650_note_property_read
 *   native_adreno_publish_stats   :1431 -> adreno650_publish_stats
 *   native_adreno_published_service :1436 -> adreno650_published_service
 *   native_adreno_bo_hook（变量） :124  -> adreno650_bo_hook
 * 为什么改名：Adreno740 与 Adreno650 将来可能同镜像共存，符号不能撞。
 * 前端（Metal/离线加速器）如果写死 native_adreno_*，落实现时再决定是否加别名，
 * 现在**不加**——空壳不承诺 ABI。
 *
 * 当前状态：**纯空壳**。每个函数打一行日志后返回 kIOReturnUnsupported / NULL，
 * 不建 service、不注册、不分配、不碰 submit/vm/ring。
 * 参数类型用前置声明的不完整类型，保证本文件单独编译时不需要其它模块的头。
 *
 * 下一步：先定 A650 的 wire ABI（对应 NativeAdrenoABI.h 的 18 个 method，
 * DESIGN §3.8 第 12 条），再让 publish 真正 registerService；在那之前
 * publish 必须继续失败，否则前端会打开一个没有 CP 的设备。
 */
#include <IOKit/IOTypes.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

struct Adreno650Vm;
struct Adreno650Submit;
struct Adreno650Ring;
struct Adreno650RingClock;
struct Adreno650Timer;
struct Adreno650AbiDeviceInfo;
struct Adreno650GpuService;

/* 官方签名（NativeAdrenoPublish.cpp:1379-1381）的前提条件写在 :1377-1378：
 * 传入的一切必须活到系统结束，且 VM/submit/ring 必须已挂到活的 GPU context 上，
 * core 不能被 open。空壳不检查这些，因为还什么都没建。 */
extern "C" IOReturn
adreno650_publish(struct Adreno650Vm *vm, struct Adreno650Submit *submit,
                  struct Adreno650Ring *ring, const struct Adreno650RingClock *clock,
                  const struct Adreno650Timer *timer,
                  const struct Adreno650AbiDeviceInfo *info,
                  uint32_t input_bits, uint32_t output_bits)
{
	IOLog("DAGU-ADRENO: publish: adreno650_publish vm=%p submit=%p ring=%p bits=%u/%u (shell)\n",
	      (void *)vm, (void *)submit, (void *)ring,
	      (unsigned)input_bits, (unsigned)output_bits);
	return kIOReturnUnsupported;
}

/* 供 NativeOfflineAccelerator 直接开 client 用（:1102）。 */
extern "C" IOReturn
adreno650_new_user_client(void *task, uint32_t type, void **out_client)
{
	IOLog("DAGU-ADRENO: publish: adreno650_new_user_client task=%p type=%u out=%p (shell)\n",
	      task, (unsigned)type, out_client);
	return kIOReturnUnsupported;
}

/* IRQ 上沿，转给 submit（:250）。 */
extern "C" void
adreno650_gpu_interrupt(uint32_t status)
{
	IOLog("DAGU-ADRENO: publish: adreno650_gpu_interrupt status=0x%08x (shell, dropped)\n",
	      (unsigned)status);
}

/* 挂死恢复钩子（:265）。 */
extern "C" IOReturn
adreno650_set_restart(void *fn, void *context)
{
	IOLog("DAGU-ADRENO: publish: adreno650_set_restart fn=%p ctx=%p (shell)\n", fn, context);
	return kIOReturnUnsupported;
}

/* 诊断：submitted / retired 计数（:1373 / :1359）。 */
extern "C" uint32_t
adreno650_fences(uint32_t *submitted, uint32_t *retired)
{
	IOLog("DAGU-ADRENO: publish: adreno650_fences submitted=%p retired=%p (shell)\n",
	      (void *)submitted, (void *)retired);
	return 0u;
}

extern "C" uint32_t
adreno650_fences_detail(uint32_t *out, uint32_t words)
{
	IOLog("DAGU-ADRENO: publish: adreno650_fences_detail out=%p words=%u (shell)\n",
	      (void *)out, (unsigned)words);
	return 0u;
}

/* 抢占诊断（:1322 / :1345）。 */
extern "C" uint32_t
adreno650_preempt_stats(uint32_t *out, uint32_t words)
{
	IOLog("DAGU-ADRENO: publish: adreno650_preempt_stats out=%p words=%u (shell)\n",
	      (void *)out, (unsigned)words);
	return 0u;
}

extern "C" void
adreno650_preempt_irq(uint32_t status)
{
	IOLog("DAGU-ADRENO: publish: adreno650_preempt_irq status=0x%08x (shell, dropped)\n",
	      (unsigned)status);
}

/* 单调时钟（:1341）。空壳返回 0，不读任何 timer——调用方必须能容忍 0。 */
extern "C" uint64_t
adreno650_now_us(void)
{
	IOLog("DAGU-ADRENO: publish: adreno650_now_us (shell, returns 0)\n");
	return 0u;
}

/* 前端读了哪个属性（:1244）。 */
extern "C" void
adreno650_note_property_read(const char *name)
{
	IOLog("DAGU-ADRENO: publish: adreno650_note_property_read name=%s (shell)\n",
	      name ? name : "(null)");
}

/* opened / closed 计数（:1431 / :1436）。 */
extern "C" uint32_t
adreno650_publish_stats(uint32_t *out, uint32_t words)
{
	IOLog("DAGU-ADRENO: publish: adreno650_publish_stats out=%p words=%u (shell)\n",
	      (void *)out, (unsigned)words);
	return 0u;
}

extern "C" void *
adreno650_published_service(void)
{
	IOLog("DAGU-ADRENO: publish: adreno650_published_service (shell, none published)\n");
	return NULL;
}

/* BO 观测钩子变量（:124 的 native_adreno_bo_hook）。空壳保持 NULL。 */
extern "C" {
void (*adreno650_bo_hook)(const void *trace) = NULL;
}
