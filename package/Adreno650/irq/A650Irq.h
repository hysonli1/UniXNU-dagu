/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Irq: RBBM/CP 中断状态机（状态寄存器轮询版）。
 *
 * ★ 更正（2026-12-04）：**本内核已有 GIC 接线能力**——`armcpu_spi_attach`
 *   在 `tree/drivers/ArmCpu/ArmCpu.cpp` 里实现，且 `NativeUfs-dagu/NativeUfs.cpp`
 *   已经用它接了 SPI 265。GPU 只是**还没接**。
 *   DTS 里 GPU 中断是 `<0 300 4 0>` = SPI 300/level-high，中断号 = 32+300 = 332。
 *   接线时要记住三条（见 `_work/patches-proposed/irq-design.md`）：
 *     ① armcpu **没有 detach** → ISR 目标必须是内核生命周期的静态对象，不能是 this；
 *     ② ISR 里**不能打日志**（`kprintf` 关中断并抢锁，会自死锁）；
 *     ③ 必须先 `armcpu_spi_attach`（它自己使能线）再 mask。
 * 当前实现是**不依赖中断控制器**的那一半：按 kernel 的 `A6XX_INT_MASK` 配置
 * RBBM_INT_0_MASK，提供 Poll() 读状态并按位解码成故障。
 * ★ 注意：清位必须经 `RBBM_INT_CLEAR_CMD(0x37)`，**不是**写 `RBBM_INT_0_STATUS(0x201)`
 *   （后者 vendor/参考都只读；写 0x201 在 level-high 线上清不掉，接 GIC 后会中断风暴）。
 */
#ifndef DAGU_GPU_A650_IRQ_H
#define DAGU_GPU_A650_IRQ_H
#include "GpuIrq.h"
#include "GpuIo.h"

namespace dagu_gpu {

class A650Irq final : public GpuIrq {
public:
    explicit A650Irq(GpuIo &io) : io_(io) {}
    Result Configure(const GpuPlatformData &data, BOOL request_only) override;
    Result FaultDetectInit() override;
    Result Enable() override;
    VOID Release() override;

    /* 读一次状态并按位解码；无故障返回 Ok。W1C 清掉已报的位。 */
    Result Poll(UINT32 *status_out) override;

private:
    GpuIo &io_;
    BOOL enabled_ = false;
};

} // namespace dagu_gpu
#endif
