/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 服务层诊断助手：方法名/返回码名/方法集渲染，以及按 pid 的连接取证表。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移，未改任何行为。 */
#ifndef DAGU_GPU_A650_DIAG_H
#define DAGU_GPU_A650_DIAG_H
#include "GpuTypes.h"
#ifdef DAGU_GPU_KERNEL
#include <IOKit/IOLib.h>

namespace dagu_gpu {

const CHAR8 *MethodName(UINT32 method);
const CHAR8 *ReturnName(IOReturn r);
/* 位图 → 可读方法名列表（位 n 对应方法号 n）。 */
const CHAR8 *BuildMethodSet(UINT32 bits, CHAR8 *out, UINT32 cap);

/* 取证：按 pid 记录连接次数/方法位图（无锁，最坏丢一次计数）。 */
struct OpenRecord {
    int     pid;
    UINT32  opens, closes, lastType, methods, calls;
};
OpenRecord *OpenRecordFor(int pid, bool create);
extern UINT32 gOpenAttempts;

} // namespace dagu_gpu
#endif
#endif
