/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 650 ZAP shader loader & TrustZone secure-mode exit.
 *
 * Matches SM8250_UniXNU-tb371fc/package/Tb371fcGpu/GpuProbe.cpp (lines 851-1004):
 *   1. Parse embedded a650_zap.elf (QcomMdt, ELF32).
 *   2. Allocate physically contiguous metadata buffer (< 2^40), clean to PoC (QcomPas).
 *   3. SCM PAS 13 through package/_Qcom/scm: PAS_INIT_IMAGE (0x42000201),
 *      PAS_MEM_SETUP (0x42000202), copy loadable segments into pil_gpu_region@0x8681a000
 *      (+0x2000) through one write-combine mapping, unmap, PAS_AUTH_AND_RESET (0x42000205).
 *   4. Submit PM4 TYPE7 CP_SET_SECURE_MODE(0x66, payload=0) via GpuCp::SubmitDirect.
 *   5. Fallback if SCM PAS 13 fails: direct write RBBM_SECVID_TRUST_CNTL(0xF400)=0.
 *
 * meta_desc_ is the IOBufferMemoryDescriptor QcomPas's allocMeta hook produced; it outlives the
 * load (retainMeta) and is released here, exactly as before the migration. */
#ifndef DAGU_GPU_A650_ZAP_H
#define DAGU_GPU_A650_ZAP_H
#include "GpuCp.h"
#include "GpuIo.h"
#include "GpuZap.h"

namespace dagu_gpu {

class A650Zap final : public GpuZap {
public:
    A650Zap(GpuIo &io, GpuCp &cp);
    ~A650Zap() override;

    Result Load() override;

private:
    GpuIo &io_;
    GpuCp &cp_;
    void *meta_desc_ = nullptr; /* IOBufferMemoryDescriptor* in kernel build */
};

} // namespace dagu_gpu
#endif
