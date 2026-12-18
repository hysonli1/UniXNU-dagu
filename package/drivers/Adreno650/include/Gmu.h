/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: thin seam over the vendored A650 kit (package/A650). */
#ifndef DAGU_GPU_GMU_H
#define DAGU_GPU_GMU_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuMemory;

class Gmu {
public:
    virtual ~Gmu() = default;

    /* Probe 阶段：只发现 GMU 资源（窗口/regulator/clock 句柄/TCM/HFI/IRQ），不使能。 */
    virtual Result Probe(const GpuPlatformData &data) = 0;
    /* Init 阶段：固件预分配与解析、HFI 内存/队列初始化；不使能。 */
    virtual Result LoadFirmwarePrealloc() = 0;
    /* kit exposes a monolithic cold start; the split methods below stay for
     * future finer-grained hardware layers. */
    virtual Result StartColdBoot() = 0;
    virtual VOID AttachMemory(GpuMemory *) {}
    virtual Result HfiInit() = 0;
    virtual Result RscPdcInit() = 0;
    virtual Result DownloadTcm() = 0;
    virtual Result BootCm3() = 0;
    virtual Result WaitFwInit(UINT32 timeout_us) = 0;
    virtual Result SptpracEnable() = 0;
    virtual Result HfiCtrlInit() = 0;
    virtual Result HfiProtocolStart() = 0;
    virtual Result OobSet(BOOL enable) = 0;
    virtual Result LoadAndStartHfi() = 0;
    virtual Result ColdStart() = 0;
    virtual Result PowerGx(UINT32 perf_index) = 0;
    /* 运行期纯 HFI msg 30（GX_BW_PERF_VOTE）投票：不做 OOB/GX 上电握手，
     * 由持有 GMU HFI 的后台线程在独立锁下串行调用；缺省 Unsupported。 */
    virtual Result SetGxPerfIndex(UINT32 perf_index) { (void)perf_index; return Result::Unsupported; }
    virtual VOID Reset() = 0;
};

} // namespace dagu_gpu
#endif
