/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* v116 退休队列的**去重判据**（header-only，内核与 host 单测共用）。
 *
 * 退休队列本身（环、owner 作废、降级补偿、退休线程）依赖 IOLock/线程原语，只在设备
 * 构建里编译；但"要不要真的做一轮维护"这个决定是两个纯整数比较，正是 v115b 里
 * CacheMaint 占 85% CPU 的根因所在 —— 4 个 WaitFence 线程 + 退休线程会反复对同一批
 * fence 做全量 dc civac。把它抽成共用函数，host 单测可以直接钉住：
 *   - 同一个 fence 第二次进来必须返回 false（一次比较、0 维护）；
 *   - hw 水位回退/乱序时绝不允许把软件水位往回拨（只前进）。
 * 语义与官方 NativeAdrenoVm 的 "hw_retired <= software_retired ⇒ nothing to do" 相同；
 * 用有符号差值是为了让 seq 回绕（UINT32）仍然可比较。 */
#ifndef DAGU_GPU_A650_RETIRE_H
#define DAGU_GPU_A650_RETIRE_H
#include "GpuTypes.h"

namespace dagu_gpu {

/* true = hw_retired 严格超过软件水位，这一轮必须推进维护。 */
static inline BOOL RetireTargetAdvanced(UINT32 software_retired, UINT32 hw_retired)
{
    return (INT32)(hw_retired - software_retired) > 0;
}

/* 单调水位：只能前进，任何"更早"的 target（并发 follower 的陈旧快照）都不生效。 */
static inline UINT32 RetireWatermarkNext(UINT32 software_retired, UINT32 target)
{
    return RetireTargetAdvanced(software_retired, target) ? target : software_retired;
}

} // namespace dagu_gpu
#endif
