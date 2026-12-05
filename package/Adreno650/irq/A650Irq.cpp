/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adapted from: vendor drivers/gpu/msm/adreno_a6xx.c (A6XX_INT_MASK /
 * a6xx_irq_funcs[32]) 与 a6xx_reg.h 的中断位定义。只取"寄存器与位含义"；
 * 中断投递在本端口尚无 GIC，故以状态轮询呈现。 */
#include "A650Irq.h"
#include "A650Regs.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {
namespace {

using regs::kRbbmInt0Mask;
using regs::kRbbmInt0Status;
using regs::kRbbmIntClearCmd;
using regs::kCpIntStatus;
using regs::kCpHwFault;

/* a6xx 中断位（a6xx_reg.h:11-32） */
constexpr UINT32 kIntCpAhbError       = 1;
constexpr UINT32 kIntAtbAsyncOverflow = 6;
constexpr UINT32 kIntRbbmGpcError     = 7;
constexpr UINT32 kIntCpSw             = 8;
constexpr UINT32 kIntCpHwError        = 9;
constexpr UINT32 kIntCpIb2            = 13;
constexpr UINT32 kIntCpIb1            = 14;
constexpr UINT32 kIntCpRb             = 15;
constexpr UINT32 kIntCpCacheFlushTs   = 20;
constexpr UINT32 kIntRbbmAtbOverflow  = 22;
constexpr UINT32 kIntRbbmHangDetect   = 23;
constexpr UINT32 kIntUcheOobAccess    = 24;
constexpr UINT32 kIntUcheTrapIntr     = 25;
constexpr UINT32 kIntTsbWriteError    = 28;

/* A6XX_INT_MASK（adreno_a6xx.c:1425-1438），逐位等价。 */
constexpr UINT32 kA6xxIntMask =
    (1u << kIntCpAhbError) | (1u << kIntAtbAsyncOverflow) | (1u << kIntRbbmGpcError) |
    (1u << kIntCpSw) | (1u << kIntCpHwError) | (1u << kIntCpIb2) | (1u << kIntCpIb1) |
    (1u << kIntCpRb) | (1u << kIntCpCacheFlushTs) | (1u << kIntRbbmAtbOverflow) |
    (1u << kIntRbbmHangDetect) | (1u << kIntUcheOobAccess) | (1u << kIntUcheTrapIntr) |
    (1u << kIntTsbWriteError);

/* 只关心"出错"的位；CP_RB / CACHE_FLUSH_TS 是正常完成信号。 */
constexpr UINT32 kErrorMask =
    (1u << kIntCpAhbError) | (1u << kIntAtbAsyncOverflow) | (1u << kIntRbbmGpcError) |
    (1u << kIntCpHwError) | (1u << kIntRbbmAtbOverflow) | (1u << kIntUcheOobAccess) |
    (1u << kIntUcheTrapIntr) | (1u << kIntTsbWriteError) | (1u << kIntRbbmHangDetect);

/* CP 内部错误位（a6xx_reg.h:36-43） */
constexpr UINT32 kCpOpcodeError     = 0;
constexpr UINT32 kCpUcodeError      = 1;
constexpr UINT32 kCpCpHwFaultError  = 2;
constexpr UINT32 kCpRegProtectError = 4;
constexpr UINT32 kCpAhbErrorBit     = 5;
constexpr UINT32 kCpVsdParityError  = 6;
constexpr UINT32 kCpIllegalInstr    = 7;

} // namespace

Result A650Irq::Configure(const GpuPlatformData &data, BOOL request_only)
{
    if (!data.base[(UINT32)Window::Gpu]) return Result::Argument;
    /* request_only 语义来自 Linux probe：申请但保持关闭。这里没有中断控制器可
     * 申请，因此只把 GPU 侧掩码配好；等平台 GIC 就位后再补真正的 enable。 */
    io_.Write(Window::Gpu, kRbbmInt0Mask * 4, kA6xxIntMask);
    io_.Barrier();
    LOG_S_INFO(TAG_GPU, "irq", "rbbm int mask=0x%x (request_only=%u, gic=absent)\n",
               (UINT32)io_.Read(Window::Gpu, kRbbmInt0Mask * 4), (UINT32)request_only);
    return Result::Ok;
}

Result A650Irq::FaultDetectInit()
{
    /* a6xx 的故障检测靠 RBBM hang detect，而它的门限寄存器
     * RBBM_INTERFACE_HANG_INT_CNTL(0x1f) **必须在上电之后**写：Linux 在
     * a6xx_hw_init 里写（adreno_a6xx.c:565-566），对应到这里是
     * A650Cp::HwInit（GX 已开，A650Cp.cpp "hw_init" 注释）。
     *
     * 这里原先写 RBBM_INT_0_STATUS(0x201) 当 W1C —— 该寄存器只读，写它既不清
     * 位也挡不住下一次中断（kgsl 全树无写点，adreno.c:701 只读）。而且本函数在
     * GpuDevice::Init 阶段调用，**早于** StartGmu 上电（DaguGpuEntry.cpp:97-106），
     * 与"时钟未开时读寄存器会挂总线"（GpuDevice.cpp:26-27）自相矛盾。
     * 因此本函数不再碰任何 GPU 寄存器。 */
    LOG_S_INFO(TAG_GPU, "irq",
               "fault detect: no pre-power register access; hang threshold is set in cp hw_init\n");
    return Result::Ok;
}

Result A650Irq::Enable()
{
    enabled_ = true;
    LOG_S_INFO(TAG_GPU, "irq", "enabled (status-polled; SPI 300 waits for platform GIC)\n");
    return Result::Ok;
}

VOID A650Irq::Release()
{
    if (!enabled_) return;
    io_.Write(Window::Gpu, kRbbmInt0Mask * 4, 0);
    io_.Barrier();
    enabled_ = false;
}

Result A650Irq::Poll(UINT32 *status_out)
{
    const UINT32 status = io_.Read(Window::Gpu, kRbbmInt0Status * 4);
    if (status_out) *status_out = status;
    if (!status) return Result::Ok;

    const UINT32 errs = status & kErrorMask;
    if (errs) {
        const UINT32 cp_int = io_.Read(Window::Gpu, kCpIntStatus * 4);
        const UINT32 cp_fault = io_.Read(Window::Gpu, kCpHwFault * 4);
        LOG_S_ERROR(TAG_GPU, "irq",
                    "fault: rbbm_status=0x%x errs=0x%x cp_int_status=0x%x cp_hw_fault=0x%x "
                    "(opcode=%u ucode=%u hw=%u protect=%u ahb=%u parity=%u illegal=%u)\n",
                    status, errs, cp_int, cp_fault,
                    (UINT32)((cp_int >> kCpOpcodeError) & 1u),
                    (UINT32)((cp_int >> kCpUcodeError) & 1u),
                    (UINT32)((cp_int >> kCpCpHwFaultError) & 1u),
                    (UINT32)((cp_int >> kCpRegProtectError) & 1u),
                    (UINT32)((cp_int >> kCpAhbErrorBit) & 1u),
                    (UINT32)((cp_int >> kCpVsdParityError) & 1u),
                    (UINT32)((cp_int >> kCpIllegalInstr) & 1u));
        /* ack 走唯一的清位口 0x37（adreno.c:710-711、NativeAdrenoIrq.cpp:112-113）。
         * Linux 对 AHB 位(bit1)单独延后清（adreno.c:734-737），因为它要等对应的
         * AHB 从设备错误源先被清掉；我们没有那套逐位 handler，只清不全清就会让
         * level 线一直高着 —— 这里整字清掉（参考实现 GpuProbe.cpp:1011 同样整字清）。
         * CP_INTERRUPT_STATUS(0x823) 是只读寄存器：kgsl 只读（adreno_a6xx.c:1177）、
         * 参考实现也只读（NativeAdrenoIrq.cpp:124），写它没有先例。 */
        io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, status);
        io_.Barrier();
        return Result::Fault;
    }

    /* 只有正常完成位（CP_RB / CACHE_FLUSH_TS）：清掉并返回 Ok。 */
    io_.Write(Window::Gpu, kRbbmIntClearCmd * 4, status);
    io_.Barrier();
    return Result::Ok;
}

} // namespace dagu_gpu
