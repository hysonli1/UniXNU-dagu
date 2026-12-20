/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DaguDispFpsTracker -- 内核全局真实送屏 FPS 的无锁 O(1) 滑动窗口追踪器。
 *
 * 纯算法、无内核头依赖（只包含 package/core/Common/types.h），因此可直接做宿主单测。
 * 布局：
 *   - timestamps_ns[256]：固定 256 槽环形缓冲区。120 Hz 下覆盖 > 2.1 s，240 Hz 下
 *     覆盖 > 1.06 s，1 秒统计窗口内绝不会被绕圈覆盖；
 *   - write_seq：写者单调递增计数（未取模）。槽位 idx = seq & 255，最新槽 =
 *     (write_seq - 1) & 255。
 * 并发模型：单写者（送屏 retire 热路径）+ 任意多读者（HWMonitor Pull / diagd）。
 *   - 写者：先写时间戳（release），再推进 write_seq（release）；
 *   - 读者：先取 write_seq（acquire）快照，再从新到旧无锁扫描，最多 256 槽，最后
 *     核对写者没有在扫描期间绕完整一圈（推进 >= 256 帧，120 Hz 下需 > 2.1 s）。
 *   全程无锁、0 分配、0 日志、O(1) 写入；读取 O(窗口内帧数) <= 256。
 *
 * 语义（采样结果 DaguDispFpsSample）：
 *   count == 0 -> fps = 0, frame_us = 0（静止屏幕自动归零，不粘旧数字）
 *   count == 1 -> fps = 1, frame_us = 0（不除零）
 *   count >= 2 -> fps = count（过去 1000 ms 内退休帧数，整数 FPS）
 *                 frame_us = (newest_ns - oldest_ns) / ((count - 1) * 1000)
 *   now_ns < ts（时钟倒退/读写竞态）、ts == 0（空槽）或 age > 1 s 一律提前停止，
 *   不会发生无符号下溢或除零。
 */
#ifndef DAGU_DISP_FPS_TRACKER_H
#define DAGU_DISP_FPS_TRACKER_H

#include "types.h"

#define DAGU_DISP_FPS_TRACKER_SLOTS 256u
#define DAGU_DISP_FPS_TRACKER_MASK  (DAGU_DISP_FPS_TRACKER_SLOTS - 1u)
#define DAGU_DISP_FPS_WINDOW_NS     1000000000ULL

/* HWMonitor 节点契约（DaguDisplayGlue.cpp 注册、宿主单测核对容量），与算法共用一份字面量。 */
#define DAGU_DISP_NODE_GROUP            "disp"
#define DAGU_DISP_NODE_FPS_PATH         "disp.fps"
#define DAGU_DISP_NODE_FRAME_US_PATH    "disp.frame_us"
#define DAGU_DISP_NODE_RETIRE_PATH      "disp.retire_count"
#define DAGU_DISP_NODE_FPS_UNIT         "fps"
#define DAGU_DISP_NODE_FRAME_US_UNIT    "us"

typedef struct DaguDispFpsTracker {
    UINT64 timestamps_ns[DAGU_DISP_FPS_TRACKER_SLOTS];
    /* 通过 __atomic_* 访问；普通加载/存储必须避免。 */
    UINT64 write_seq;
} DaguDispFpsTracker;

typedef struct DaguDispFpsSample {
    UINT64 count;
    UINT64 fps;
    UINT64 frame_us;
    UINT64 oldest_ns;
    UINT64 newest_ns;
} DaguDispFpsSample;

/* 清空（仅宿主单测/复位用；生产路径直接静态零初始化，不调用）。 */
static inline VOID dagu_disp_fps_tracker_reset(DaguDispFpsTracker *tracker)
{
    UINTN i;

    if (tracker == NULL) return;
    for (i = 0; i < DAGU_DISP_FPS_TRACKER_SLOTS; ++i) {
        __atomic_store_n(&tracker->timestamps_ns[i], 0ULL, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&tracker->write_seq, 0ULL, __ATOMIC_RELEASE);
}

/* 写路径：送屏 retire 热路径调用。O(1)、无锁、不分配、零日志。 */
static inline VOID dagu_disp_fps_tracker_record(DaguDispFpsTracker *tracker, UINT64 now_ns)
{
    UINT64 seq;
    UINT64 idx;

    if (tracker == NULL) return;
    seq = __atomic_load_n(&tracker->write_seq, __ATOMIC_RELAXED);
    idx = seq & (UINT64)DAGU_DISP_FPS_TRACKER_MASK;
    __atomic_store_n(&tracker->timestamps_ns[idx], now_ns, __ATOMIC_RELEASE);
    __atomic_store_n(&tracker->write_seq, seq + 1ULL, __ATOMIC_RELEASE);
}

/* 读路径：HWMonitor Pull 回调调用，传入当前 now_ns。 */
static inline VOID dagu_disp_fps_tracker_sample(const DaguDispFpsTracker *tracker,
                                                UINT64 now_ns, DaguDispFpsSample *out)
{
    UINT32 attempt;

    if (out == NULL) return;
    out->count = 0;
    out->fps = 0;
    out->frame_us = 0;
    out->oldest_ns = 0;
    out->newest_ns = 0;
    if (tracker == NULL) return;

    /* 正常一次就成功；只有写者在扫描期间绕完整一圈才重试一次。 */
    for (attempt = 0; attempt < 2u; ++attempt) {
        const UINT64 seq_end = __atomic_load_n(&tracker->write_seq, __ATOMIC_ACQUIRE);
        UINT64 limit;
        UINT64 count = 0;
        UINT64 oldest = 0;
        UINT64 newest = 0;
        UINT64 prev = 0;
        UINT64 k;
        UINT64 seq_after;

        if (seq_end == 0ULL) return;
        limit = (seq_end < (UINT64)DAGU_DISP_FPS_TRACKER_SLOTS)
                    ? seq_end
                    : (UINT64)DAGU_DISP_FPS_TRACKER_SLOTS;
        for (k = 0; k < limit; ++k) {
            const UINT64 idx =
                (seq_end - 1ULL - k) & (UINT64)DAGU_DISP_FPS_TRACKER_MASK;
            const UINT64 ts =
                __atomic_load_n(&tracker->timestamps_ns[idx], __ATOMIC_ACQUIRE);

            if (ts == 0ULL) break;                           /* 空槽 */
            if (ts > now_ns) break;                          /* 时间倒退/读写竞态：不下溢 */
            if (k != 0ULL && ts > prev) break;               /* 单调性：回扫应非递增 */
            if (now_ns - ts > DAGU_DISP_FPS_WINDOW_NS) break; /* 超出 1 秒窗口 */
            if (count == 0ULL) newest = ts;
            oldest = ts;
            ++count;
            prev = ts;
        }
        seq_after = __atomic_load_n(&tracker->write_seq, __ATOMIC_ACQUIRE);
        if ((seq_after - seq_end) < (UINT64)DAGU_DISP_FPS_TRACKER_SLOTS) {
            out->count = count;
            out->oldest_ns = oldest;
            out->newest_ns = newest;
            if (count == 0ULL) {
                out->fps = 0;
                out->frame_us = 0;
            } else if (count == 1ULL) {
                out->fps = 1;
                out->frame_us = 0;
            } else {
                out->fps = count;
                out->frame_us = (newest - oldest) / ((count - 1ULL) * 1000ULL);
            }
            return;
        }
    }
}

#endif /* DAGU_DISP_FPS_TRACKER_H */
