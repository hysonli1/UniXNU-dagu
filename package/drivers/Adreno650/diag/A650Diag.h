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

/* 连接取证表容量：**每个 pid 一条**（同进程的多条连接共用一条 rec，见
 * A650UserClient.cpp 的 recordMethod/noteClose）。12 太小 —— 真机一次会话里
 * backboardd / SpringBoard / Wallpaper / Poster 加上反复开关的探针连接很容易把表
 * 打满，之后新 pid 的 ATTEMPT/CLOSE 就没有记录（取证断档，连"爆槽的是谁"都看不出来）。
 * 40 覆盖真机观察到的 pid 峰值并留余量；表项 24 B，静态占用 960 B。
 * 这个常量是该表的**唯一**容量来源，不要在 .cpp 里再写裸数字。 */
constexpr UINT32 kMaxOpenRecords = 40;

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
