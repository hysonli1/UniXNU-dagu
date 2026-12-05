/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite: CP/ring front-end (Linux a6xx_rb_start / a6xx_start). */
#ifndef DAGU_GPU_CP_H
#define DAGU_GPU_CP_H
#include "GpuPlatformData.h"
#include "GpuTypes.h"

namespace dagu_gpu {

class GpuCp {
public:
    virtual ~GpuCp() = default;
    virtual Result Init() = 0;       /* RB/SQE base, CP_ME_INIT */
    virtual Result RingStart() = 0;
    /* 自检：让 CP 真的写一块内存并读回校验。默认不支持。 */
    virtual Result SelfTest() { return Result::Unsupported; }
    /* 提交若干 IB（GPU VA + 字节数），末尾跟 fence 并等完成。默认不支持。 */
    virtual Result SubmitIbs(const UINT64 *iovas, const UINT32 *bytes, UINT32 count,
                             UINT32 seq, UINT32 *fence_out)
    {
        (void)iovas; (void)bytes; (void)count; (void)seq; (void)fence_out;
        return Result::Unsupported;
    }
    virtual Result WaitFence(UINT32 seq) { (void)seq; return Result::Unsupported; }
    /* 带超时的等待：timeout_ns == 0 表示只轮询一次（官方 NativeAdrenoAbiWaitFence 语义）。 */
    virtual Result WaitFenceTimeout(UINT32 seq, UINT64 timeout_ns)
    {
        (void)seq; (void)timeout_ns;
        return Result::Unsupported;
    }
    /* GPU always-on 计数器（官方 NativeAdrenoAbiTimestamp.ticks）。默认不支持。 */
    virtual Result Timestamp(UINT64 *ticks) { (void)ticks; return Result::Unsupported; }
    /* 单调递增的 fault / suspend 计数（官方 NativeAdrenoAbiStatus）。 */
    virtual VOID Status(UINT64 *faults, UINT64 *suspends) { (void)faults; (void)suspends; }
    /* 诊断/自测用：把一段 PM4 直接放进 ring 并等消费（不写 fence）。默认不支持。 */
    virtual Result SubmitDirect(const UINT32 *pkt, UINT32 dwords)
    {
        (void)pkt; (void)dwords;
        return Result::Unsupported;
    }  /* ringbuffer start */
};

} // namespace dagu_gpu
#endif
