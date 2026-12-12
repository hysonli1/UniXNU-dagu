/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GpuPlatformData.h"

namespace dagu_gpu {

Result GpuPlatformData::ValidateProbe() const
{
    for (UINT32 i = 0; i < (UINT32)Window::Count; i++) {
        if (!base[i] || !bytes[i]) return Result::Argument;
    }
    if (!gfx_count || !mx_count || !cx_count) return Result::Argument;
    return Result::Ok;
}

Result GpuPlatformData::ValidateFirmware() const
{
    if (!gmu_firmware || !gmu_firmware_bytes) return Result::FirmwareFailed;
    if (!sqe_firmware || !sqe_firmware_bytes) return Result::FirmwareFailed;
    if (perf_index < 1 || perf_index > gfx_count) return Result::Argument;
    return Result::Ok;
}

Result GpuPlatformData::Validate() const
{
    Result r = ValidateProbe();
    if (r != Result::Ok) return r;
    return ValidateFirmware();
}

} // namespace dagu_gpu
