/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ISR ↔ 提交路径之间的事件令牌与遥测记账。
 *
 * 为什么是自由函数 + 文件级静态对象、而不是 A650Irq 的成员：
 *   本内核的 SPI 注册表**没有 detach**，handler 一旦注册就活到平台关闭
 *   （tree/drivers/ArmCpu/ArmCpu.cpp:1329-1330 "Keep all handlers until platform
 *   shutdown"）。而 A650Irq 会被 GpuDevice::Stop() delete（core/GpuDevice.cpp），
 *   随后的 GpuIo 也会被删。所以 ISR 只能引用内核生命周期的静态对象，绝不解引用
 *   A650Irq / GpuIo 的宿主对象。
 *
 * 本头文件不引任何 IOKit/kern 头：host 测试也编译 A650Irq.cpp、A650Submit.cpp 与
 * A650Publish.cpp（package/Adreno650/tests/run-host-tests.sh），事件类型只在各自
 * TU 内部转换（event_t 是 void*，取 &gFenceEvent 的地址当令牌）。
 *
 * 计数器一律用 __atomic_* 访问（ISR 写、线程读、跨核），volatile 只是为了让不带
 * 原子的诊断读也能看到新值。 */
#ifndef DAGU_GPU_A650_IRQ_SHARED_H
#define DAGU_GPU_A650_IRQ_SHARED_H
#include "GpuTypes.h"

namespace dagu_gpu {
namespace irq {

/* 等待方把它的**地址**当事件令牌：assert_wait_timeout / thread_wakeup 用同一个
 * 地址（cp/A650Submit.cpp 的 FenceSleepOnce ↔ irq/A650Irq.cpp 的 ISR）。 */
extern volatile UINT32 gFenceEvent;

/* 接线状态（1 = 是）。 */
extern volatile UINT32 gIrqAttached;   /* armcpu_spi_attach(332) 成功 */
extern volatile UINT32 gIrqReady;      /* Start() 已 unmask，且没被风暴/hang 关掉；
                                        * 提交侧据此决定睡眠还是退回轮询 */
extern volatile UINT32 gIrqMasked;     /* 1 = 线当前被我们 mask 着（attach 后到
                                        * Start 前也是 1） */

/* ISR 记账（只在 ISR 里写，线程上下文只读）。 */
extern volatile UINT32 gIrqCount;      /* ISR 进入次数（对照 armcpu_spi_count） */
extern volatile UINT32 gIrqSeen;       /* 累计 RBBM_INT_0_STATUS 位或 */
extern volatile UINT32 gIrqFenceWakes; /* bit20 CP_CACHE_FLUSH_TS 次数 */
extern volatile UINT32 gIrqSleeps;     /* FenceSleepOnce 真正进 thread_block 的次数 */
extern volatile UINT32 gIrqCpHwErrors; /* bit9 CP_HW_ERROR 次数 */
extern volatile UINT32 gIrqHangs;      /* bit23 RBBM_HANG_DETECT 次数 */
extern volatile UINT32 gIrqCpInt;      /* bit9 时抓的 CP_INTERRUPT_STATUS(0x823) */
extern volatile UINT32 gIrqCpHwFault;  /* bit9 时抓的 CP_HW_FAULT(0x821) */
extern volatile UINT32 gIrqCpProtect;  /* bit9 时抓的 CP_PROTECT_STATUS(0x824) */

} // namespace irq
} // namespace dagu_gpu
#endif
