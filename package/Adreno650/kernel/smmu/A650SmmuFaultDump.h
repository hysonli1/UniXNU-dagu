/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SMMU 故障现场打印（GAP-22 Phase 1）。
 *
 * 双 context bank 之后，“哪一侧翻译失败”是排障的第一分叉点：GPU/CP 侧在 CB0，
 * GMU 侧在 CB1。只看 CB0 会把 GMU 的 permission/translation fault 报成
 * “SMMU 干净”，于是所有人继续往 CP 上找。所以这里固定读 **两个** bank 的
 * FSR / FAR(64-bit) / FSYNR0，任一 bank 的 (fsr & 0xff) 非 0 就打 LOG_ERROR。
 *
 * 偏移全部取自 include/A650SmmuRegs.h；本文件是 header-only，便于 host 单测
 * 直接验证“真的读到了 CB1 的 0x9058/0x9060/0x9064/0x9068”，而不用把
 * A650GmuColdStart.cpp（依赖 kit 固件符号）拖进 host 链接。
 */
#ifndef DAGU_GPU_A650_SMMU_FAULT_DUMP_H
#define DAGU_GPU_A650_SMMU_FAULT_DUMP_H
#include "A650SmmuRegs.h"
#include "DebugUtil/DebugUtil.h"
#include "GpuIo.h"

namespace dagu_gpu {

/* 读并打印一个 context bank 的故障状态。返回 TRUE = 该 bank 真的报故障。 */
inline BOOL DumpSmmuBankFault(GpuIo &io, UINT32 bank)
{
    const UINT32 cb = SmmuCbOffset(bank);
    const UINT32 fsr = io.Read(Window::Smmu, cb + kCbFsr);
    const UINT64 far = ((UINT64)io.Read(Window::Smmu, cb + kCbFarHi) << 32) |
                       (UINT64)io.Read(Window::Smmu, cb + kCbFarLo);
    const UINT32 fsynr = io.Read(Window::Smmu, cb + kCbFsynr0);
    /* FSR 是位标志（TF=bit1/AFF=bit2/PF=bit3/EF=bit4/TLBMCF=5/TLBLKF=6/ASF=7/
     * UUT=8/MULTI=31），不是 ARMv8 DFSR 的 FS 码；低 8 位为 0 表示没有故障
     * （0x400 之类是状态位）。FSYNR0：IND=bit6(取指)、PNU=bit5(1=特权)、WNR=bit4(写)。 */
    if ((fsr & 0xffu) == 0u) {
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "cb%u clean: fsr=0x%x fsynr0=0x%x\n", bank, fsr, fsynr);
        return false;
    }
    LOG_ERROR(TAG_GPU, GPU_SMMU,
              "cb%u fault: fsr=0x%x(TF=%u AFF=%u PF=%u EF=%u MULTI=%u) far=0x%llx "
              "fsynr0=0x%x(IND=%u PNU=%u WNR=%u)\n",
              bank, fsr,
              (UINT32)((fsr >> 1) & 1u), (UINT32)((fsr >> 2) & 1u),
              (UINT32)((fsr >> 3) & 1u), (UINT32)((fsr >> 4) & 1u),
              (UINT32)((fsr >> 31) & 1u),
              (unsigned long long)far, fsynr,
              (UINT32)((fsynr >> 6) & 1u), (UINT32)((fsynr >> 5) & 1u),
              (UINT32)((fsynr >> 4) & 1u));
    return true;
}

/* GFSR + 两个 bank 一起打。返回 TRUE = 任一 bank 有故障。 */
inline BOOL DumpSmmuFaultAll(GpuIo &io)
{
    const UINT32 gfsr = io.Read(Window::Smmu, kSmmuGfsr);
    const BOOL cb0 = DumpSmmuBankFault(io, kSmmuCbGpu);
    const BOOL cb1 = DumpSmmuBankFault(io, kSmmuCbGmu);
    if (!cb0 && !cb1) {
        LOG_DEBUG(TAG_GPU, GPU_SMMU, "smmu clean: gfsr=0x%x cb0/cb1 fault-free\n", gfsr);
        return false;
    }
    LOG_ERROR(TAG_GPU, GPU_SMMU, "smmu gfsr=0x%x cb0_fault=%u cb1_fault=%u\n",
              gfsr, (UINT32)cb0, (UINT32)cb1);
    return true;
}

} // namespace dagu_gpu
#endif
