/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GpuPlatformData loader placeholder (M1): DTS ranges + boot args + firmware blobs. */
#ifndef DAGU_GPU_A650_PLATFORM_DATA_H
#define DAGU_GPU_A650_PLATFORM_DATA_H
#include "GpuPlatformData.h"

namespace dagu_gpu {

/* Fills base/bytes from the SM8250 DTS values in A650GmuPower.h, firmware from
 * package/A650, and boot args (dagu-a650*, dagu-gpu-*). Returns Argument/FirmwareFailed
 * before any hardware is touched. */
Result LoadA650PlatformData(GpuPlatformData *out);

} // namespace dagu_gpu
#endif
