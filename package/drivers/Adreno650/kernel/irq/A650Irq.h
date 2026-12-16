/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650Irq: RBBM/CP 中断状态机（真中断 ISR + 线程侧轮询兜底）。
 *
 * 中断线是 GIC SPI 300 / INTID 332 / level-high（DTB `interrupts = <0 300 4 0>`，
 * sm8250.dtsi:75）。本内核已有 SPI 接线 API `armcpu_spi_attach`
 * （tree/drivers/ArmCpu/ArmCpu.cpp:1319-1327），UFS 已在用（NativeUfs.cpp:1176-1177），
 * GPU 以前只是没接。接线后本类分三层：
 *
 *   1. ISR（primary interrupt context，EOI 之前）：读 0x201 → 写 0x37 ack →
 *      记账/风暴防护/关 mask → thread_wakeup 唤醒 fence 等待者。
 *      **ISR 里不打日志**：kprintf 关中断并抢自旋锁（pexpert/arm/pe_kprintf.c），
 *      可能和被它打断的日志者互锁。
 *   2. Start()（线程上下文，CP 自检通过后）：清掉上电/自检期间积的旧位，再解开
 *      SPI mask —— 中断从这里开始投递。
 *   3. Poll()（线程上下文诊断）：读一次状态并按位解码；不是 ISR 的替代品。
 *
 * 接线失败（GIC 未就绪 / SPI 槽满 / INTID 被占用 / `dagu-gpu-irq=0`）**不致命**：
 * Enable() 返回 Ok 并降级为轮询（GpuDevice::StartEngine 把 Enable()/Start() 的
 * 返回值当致命错误，见 core/GpuDevice.cpp）。
 * ★ 清位必须经 `RBBM_INT_CLEAR_CMD(0x37)`，**不是**写 `RBBM_INT_0_STATUS(0x201)`
 *   （后者 vendor/参考都只读；写 0x201 在 level-high 线上清不掉，接 GIC 后会风暴）。
 * ★ `kInt*` 常量是**位号**，掩码必须用 A650Irq.cpp 里的 `kBit*` 移位值。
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
    /* 申请 SPI 并保持 masked（armcpu 的 attach 自己会把线使能，所以这里立刻关掉）。 */
    Result Enable() override;
    /* 清旧状态 → 解开 mask，中断开始投递（CP 自检之后调用）。 */
    Result Start() override;
    /* 先关 GIC 的线，再关 GPU 侧 mask。armcpu 没有 detach，handler 会活到平台关闭，
     * 所以还必须把 ISR 目标置为 inactive。 */
    VOID Release() override;

    /* 读一次状态并按位解码；无故障返回 Ok。清位走 0x37。 */
    Result Poll(UINT32 *status_out) override;

    BOOL Attached() const { return attached_; }   /* armcpu_spi_attach(332) 成功 */
    BOOL Masked() const { return masked_; }       /* 线当前被我们 mask 着 */
    UINT64 IrqCount() const;                      /* ISR 进入次数（irq::gIrqCount） */

private:
    GpuIo &io_;
    BOOL enabled_ = false;
    BOOL attached_ = false;
    BOOL masked_ = false;
};

} // namespace dagu_gpu
#endif
