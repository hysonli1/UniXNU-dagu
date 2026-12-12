/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* v116 共享状态页（4 KiB RO，方法 21 / IOConnectMapMemory64('STAT')）的 seqlock 写入器。
 *
 * 单独抽出来（header-only、两种构建都编译）的唯一目的是让 host 单测能直接钉住这条
 * 用户态可见的时序契约：**seq 偶数是唯一有效快照**，payload 必须先于偶 seq 落地。
 * 内核侧调用点仍然只经 `PublishSharedStatusLocked()`，由 `gRetireLock` 串行化写者；
 * host 单测在自己的缓冲上单线程调用，不共享 `gStatusLine`（那是内核构建才有的）。 */
#ifndef DAGU_GPU_A650_STATUS_PAGE_H
#define DAGU_GPU_A650_STATUS_PAGE_H
#include "A650Abi.h"

namespace dagu_gpu {

/* 严格顺序：seq+1（奇）→ RELEASE 栅栏 → 逐字段 RELAXED 写 → seq+2（偶）RELEASE。
 * magic/version 不在本函数里写：它们由分配方在清零后写一次，发布后不应再变化
 * （状态页是"内核单方面写、用户态只读"的共享内存，改魔术字等于让读者重新识别页面）。
 * 同型机实现 NativeAdrenoPublish.cpp:254-274 是同一套顺序。 */
static inline VOID PublishStatusSnapshot(volatile abi::SharedStatus *p, UINT32 flags,
                                        UINT32 issued, UINT32 retired, UINT32 faults,
                                        UINT32 suspends)
{
    if (!p) return;
    const UINT32 s = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);   /* payload 不得重排到奇 seq 之前 */
    __atomic_store_n(&p->flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&p->submitted, issued, __ATOMIC_RELAXED);
    __atomic_store_n(&p->global_retired, retired, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[0], retired, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[1], 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->fault_epoch, faults, __ATOMIC_RELAXED);
    __atomic_store_n(&p->suspends, suspends, __ATOMIC_RELAXED);
    __atomic_store_n(&p->recovery_epoch, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 2u, __ATOMIC_RELEASE);   /* 发布快照 */
}

} // namespace dagu_gpu
#endif
