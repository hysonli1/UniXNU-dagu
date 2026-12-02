/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: immutable platform data (DTS / cmd-db / boot args). */
#ifndef DAGU_GPU_PLATFORM_DATA_H
#define DAGU_GPU_PLATFORM_DATA_H
#include "GpuTypes.h"
#include "types.h"

namespace dagu_gpu {

enum { kMaxOpp = 16 };

struct OppEntry {
    UINT32 freq_khz;
    UINT32 rpmh_level;
};

struct GpuPlatformData {
    ADDRESS base[(UINT32)Window::Count];
    BYTES bytes[(UINT32)Window::Count];

    OppEntry gfx[kMaxOpp], mx[kMaxOpp], cx[kMaxOpp];
    UINT32 gfx_count, mx_count, cx_count;

    /* Raw AOP command-DB level tables (RPMh levels, 16-bit words). The GMU's HFI
     * tables are built from these, not from the DTS frequency table. */
    UINT16 gfx_level[16], mx_level[16], cx_level[16];
    UINT32 gfx_level_words, mx_level_words, cx_level_words;

    /* BCM addresses for the bandwidth table: MC0, SH0, ACV, CN0. */
    UINT32 bcm[4];

    const UINT8 *gmu_firmware;
    BYTES gmu_firmware_bytes;
    const UINT8 *sqe_firmware;
    BYTES sqe_firmware_bytes;

    UINT32 perf_index;      /* GX level 1..count */
    BOOL diag;                /* DAGU_GPU_DIAG */

    /* Probe 阶段只要求 DTS/OPP/BCM 数据；固件在 Init 阶段才校验。 */
    Result ValidateProbe() const;
    Result ValidateFirmware() const;
    Result Validate() const;   /* 兼容：两者都过 */
};

} // namespace dagu_gpu
#endif
