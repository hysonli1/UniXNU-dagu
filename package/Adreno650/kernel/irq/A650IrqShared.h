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

/* ---- v118：display fence-watch 的无锁 one-shot 唤醒（GopFramebuffer <-> A650）-------
 * 为什么状态机放在 kernel/irq/ 而不是 services/：
 *   - 触发点在**硬中断上下文**（primary interrupt，EOI 之前），那里绝不可能拿 IOLock；
 *   - 显示端（../UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:310-312）只认三个
 *     extern "C" 弱符号，强定义在 services/A650Publish.cpp，而那一层是**薄包装**；
 *     真正的状态在这里。于是依赖方向严格保持 services/ -> kernel/，
 *     kernel/irq/ 一个 services/ 的头都不引（本头只引 GpuTypes.h）。
 *   - 一次性投递：`armed` 用 compare_exchange 抢占，抢到的那一个执行者（ISR 或线程）
 *     才回调 => 单次 arm 至多一次回调。
 * 跨文件/跨核访问一律 __atomic_*；volatile 只给"不带原子的诊断读"能看到新值。 */

/* 读"硬件已退休 fence"的只读钩子。由提交侧（services/A650Publish.cpp）注册，ISR 与
 * arm 的 Dekker 检查都经它取值。实现**必须无锁、不阻塞、不分配、不碰 MMIO**（会从
 * 硬中断上下文调用）；给不出可信进度（未就绪 / CP 已中毒）时返回 FALSE。 */
typedef BOOL (*RetiredFenceReader)(UINT32 *retired);
VOID SetRetiredFenceReader(RetiredFenceReader reader);
/* 取一次当前硬件 retired：有钩子就问钩子，否则报上一次已知值。成功返回 TRUE，
 * 并顺手把 gLastRetiredFence 推到更新的那个（水位单调、UINT32 回绕安全）。 */
BOOL ReadRetiredFence(UINT32 *retired);
/* 刷新水位 + 通知 watch（ISR 与线程共用；未 armed 时只是几次原子读，0 成本）。 */
VOID NoteRetiredFence(UINT32 retired);
/* UINT32 fence 回绕安全的"已到达"判据：(INT32)(retired - target) >= 0。 */
BOOL FenceReached(UINT32 retired, UINT32 target);

extern volatile UINT32 gLastRetiredFence;   /* ISR/线程最近一次读到的硬件退休 fence */
extern volatile UINT32 gDisplayWakeOn;      /* dagu-gpu-display-wake，默认 1 */
extern volatile UINT32 gDisplayWatchArmed;  /* 诊断：当前是否 armed（1 = 在等） */
extern volatile UINT32 gDisplayWatchFires;  /* 诊断：回调真的被投递的次数 */

VOID SetDisplayWakeEnabled(BOOL on);
BOOL DisplayWakeEnabled(VOID);

/* 与 NativeLegacyDisplay.cpp:310-312 / scripts/dagu/dagu-gop-display.py 的弱符号一一对应：
 *   RegisterDisplayWake(cb, ctx)：cb == NULL 是注销（等 in-flight 回调退出后才清 ctx）；
 *   ArmDisplayWatch(r0, r1, global, useSurface)：登记本次要等的目标 + Dekker 已达检查；
 *   DisarmDisplayWatch()：撤销（显示端超时/换帧时调）；
 *   NotifyDisplayFenceWatch(retired)：ISR 与退休线程的唯一"到达"通知。
 * dagu A650 只有**一条**环（ring 0 就是全局水位），所以 surface 模式下有效目标是
 * `r0Target ? r0Target : globalTarget`；两者都是 0 => 没有可等的目标，按"未到达"处理
 * （宁停不撕：宁可让显示端自己的 2 ms 定时器兜底，也绝不在没有目标时放行）。 */
VOID RegisterDisplayWake(void (*cb)(void *ctx), void *ctx);
VOID ArmDisplayWatch(UINT32 r0Target, UINT32 r1Target, UINT32 globalTarget, BOOL useSurface);
VOID DisarmDisplayWatch(VOID);
VOID NotifyDisplayFenceWatch(UINT32 retired);
/* 强唤醒（CP 中毒 / 恢复）：已经 armed 就立刻投递，别让显示端死等一个永不到来的 fence。 */
VOID ForceDisplayFenceWatch(VOID);

} // namespace irq
} // namespace dagu_gpu
#endif
