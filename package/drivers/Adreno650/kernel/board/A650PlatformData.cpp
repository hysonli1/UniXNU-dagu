/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650PlatformData.h"
#include "A650GmuPower.h"
#include "debug/DebugUtil.h"

namespace dagu_gpu {

#ifdef DAGU_GPU_KERNEL
extern "C" {
extern const unsigned char dagu_a650_gmu_firmware[];
extern const unsigned long dagu_a650_gmu_firmware_bytes;
extern const unsigned char dagu_a650_sqe_firmware[];
extern const unsigned long dagu_a650_sqe_firmware_bytes;
}
#endif

Result LoadA650PlatformData(GpuPlatformData *out)
{
    if (!out) return Result::Argument;
    GpuPlatformData d{};

    /* SM8250 DTS ranges, the same constants the kit uses (A650GmuPower.h). */
    d.base[(UINT32)Window::GccGpu] = (ADDRESS)A650_GPU_BASE_GCC_GPU;
    d.base[(UINT32)Window::GccVote] = (ADDRESS)A650_GPU_BASE_GCC_VOTE;
    d.base[(UINT32)Window::Gpucc] = (ADDRESS)A650_GPU_BASE_GPUCC;
    d.base[(UINT32)Window::Smmu] = (ADDRESS)A650_GPU_BASE_SMMU_GR0;
    d.base[(UINT32)Window::Gpu] = (ADDRESS)A650_GPU_BASE_GPU;
    d.base[(UINT32)Window::Gmu] = (ADDRESS)A650_GPU_BASE_GMU;
    d.base[(UINT32)Window::Rscc] = (ADDRESS)A650_GPU_BASE_RSCC;
    d.base[(UINT32)Window::Pdc] = 0x0b290000u;   /* qcom,gmu PDC range, DTS */

    d.bytes[(UINT32)Window::GccGpu] = 0x1000;
    d.bytes[(UINT32)Window::GccVote] = 0x1000;
    d.bytes[(UINT32)Window::Gpucc] = 0x9000;
    d.bytes[(UINT32)Window::Smmu] = 0x10000;
    /* Sizes from A650Gmu.h / A650GmuPower.h (kept local so this loader does not
     * need the HFI component headers just to fill a record). */
    d.bytes[(UINT32)Window::Gpu] = 0x40000;
    d.bytes[(UINT32)Window::Gmu] = 0x30000;
    d.bytes[(UINT32)Window::Rscc] = 0x10000;
    d.bytes[(UINT32)Window::Pdc] = 0x10000;

    /* M3/M4 额外窗口（DTS：kgsl-smmu reg 第二段 + TBU 子节点 + PDC seq）。 */
    d.base[(UINT32)Window::Tcu] = 0x3dc2000;
    d.bytes[(UINT32)Window::Tcu] = 0x20;
    d.base[(UINT32)Window::Tbu0] = 0x3dc5000;
    d.bytes[(UINT32)Window::Tbu0] = 0x1000;
    d.base[(UINT32)Window::Tbu1] = 0x3dc9000;
    d.bytes[(UINT32)Window::Tbu1] = 0x1000;
    d.base[(UINT32)Window::PdcSeq] = 0xb490000;
    d.bytes[(UINT32)Window::PdcSeq] = 0x10000;

    /* DTS gpu-opp-table_v2 的 8 个 OPP（与 kit A650GmuBuildStartup 的 gpu_hz/gpu_level
     * 同源）；mx/cx 是 GMU 的两级（0/200 MHz，RPMh level 0/48）。M2 起直接用这两张表。 */
    static const UINT32 gpu_freq_khz[8] = {0, 305000, 400000, 441600, 490000, 525000, 587000, 670000};
    static const UINT16 gpu_rpmh[8] = {0, 64, 128, 144, 192, 224, 256, 320};
    d.gfx_count = 8;
    for (UINT32 i = 0; i < 8; i++) {
        d.gfx[i].freq_khz = gpu_freq_khz[i];
        d.gfx[i].rpmh_level = gpu_rpmh[i];
    }
    /* 默认性能档显式取最高档 7（670 MHz，gfx[7]），不再依赖 0 的 fallback；
     * GpuPlatformData::ValidateFirmware() 也要求 1..gfx_count，0 会被判 Argument。 */
    d.perf_index = 7u;
    d.mx_count = 2;
    d.mx[0] = {0, 0};
    d.mx[1] = {200000, 48};
    d.cx_count = 2;
    d.cx[0] = {0, 0};
    d.cx[1] = {200000, 48};

    /* AOP cmd-db values read on this tablet (dagu-cmddb-dump=1, 2026-12-01). */
    static const UINT16 gfx[] = {0, 48, 64, 128, 144, 192, 224, 256, 320, 384, 416};
    static const UINT16 mx[]  = {0, 16, 128, 192, 224, 256, 320, 384, 416};
    static const UINT16 cx[]  = {0, 16, 64, 128, 192, 256, 320, 384, 416};
    d.gfx_level_words = (UINT32)(sizeof(gfx) / sizeof(gfx[0]));
    d.mx_level_words = (UINT32)(sizeof(mx) / sizeof(mx[0]));
    d.cx_level_words = (UINT32)(sizeof(cx) / sizeof(cx[0]));
    for (UINT32 i = 0; i < d.gfx_level_words; i++) d.gfx_level[i] = gfx[i];
    for (UINT32 i = 0; i < d.mx_level_words; i++) d.mx_level[i] = mx[i];
    for (UINT32 i = 0; i < d.cx_level_words; i++) d.cx_level[i] = cx[i];
    d.bcm[0] = 0x50000;  /* MC0 */
    d.bcm[1] = 0x50004;  /* SH0 */
    d.bcm[2] = 0x5007c;  /* ACV */
    d.bcm[3] = 0x50074;  /* CN0 */

#ifdef DAGU_GPU_KERNEL
    d.gmu_firmware = dagu_a650_gmu_firmware;
    d.gmu_firmware_bytes = (BYTES)dagu_a650_gmu_firmware_bytes;
    d.sqe_firmware = dagu_a650_sqe_firmware;
    d.sqe_firmware_bytes = (BYTES)dagu_a650_sqe_firmware_bytes;
#endif

    /* M1: 固件在 kernel build 中内嵌；host build 不链接，字段保持 NULL。 */
    *out = d;
    LOG_DEBUG(TAG_GPU, GPU_PDATA, "windows=%u gfx=%u mx=%u cx=%u bcm=0x%x/0x%x/0x%x/0x%x\n",
              (UINT32)Window::Count, d.gfx_count, d.mx_count, d.cx_count,
              d.bcm[0], d.bcm[1], d.bcm[2], d.bcm[3]);
    return Result::Ok;
}

} // namespace dagu_gpu
