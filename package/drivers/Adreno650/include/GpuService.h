/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GpuService: the product-facing lifecycle contract.
 *
 * The IOService (A650AcceleratorService, service/A650Publish.cpp) inherits IOService and implements
 * this interface by delegating to a GpuDevice. Keeping the contract in pure C++
 * lets the lifecycle be exercised on the host without IOKit.
 */
#ifndef DAGU_GPU_SERVICE_H
#define DAGU_GPU_SERVICE_H
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuService {
public:
    virtual ~GpuService() = default;

    virtual VOID Stop() = 0;
    virtual BOOL Published() const = 0;
};

} // namespace dagu_gpu
#endif
