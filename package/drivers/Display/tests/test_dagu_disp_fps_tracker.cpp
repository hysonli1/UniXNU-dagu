/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/drivers/Display/tests/test_dagu_disp_fps_tracker.cpp -- 宿主单测。
 *
 * 覆盖：
 *   - 初始空状态 -> fps=0, frame_us=0
 *   - 稳定 60 Hz（间隔 16,666,667 ns，120 帧）-> fps 59..61, frame_us 16500..16800
 *   - 稳定 120 Hz（间隔 8,333,333 ns，300 帧，跨 256 槽环形回绕）-> fps 119..121,
 *     frame_us 8250..8420，且绝不虚高
 *   - 突发后静止 > 1.1 s -> fps=0, frame_us=0
 *   - 单帧边界（含恰好 1 s）与 now_ns < ts 时间倒退保护（不下溢、不除零）
 *   - 长静止后重新出帧不残留旧窗口
 *   - HWMonitor 节点契约：disp.fps / disp.frame_us / disp.retire_count 的组/单位/路径
 *     长度满足 HwMonRegistry.h 容量，且用真实注册中心注册成功（BASIC/DETAIL 掩码语义）
 *
 * 由 tests/run-host-tests.sh 编译（C++20、-Werror、ASan+UBSan，并链接真实的
 * package/core/Common/hwmonitor/core/HwMonRegistry.cpp）。
 */
#include "types.h"
#include "DaguDispFpsTracker.h"
#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"

#include <cstdio>
#include <cstring>

namespace {

UINTN gChecks = 0u;
UINTN gFailures = 0u;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        ++gChecks;                                                                     \
        if (!(cond)) {                                                                 \
            ++gFailures;                                                               \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                                              \
    } while (0)

UINT64 FeedFrames(DaguDispFpsTracker *tracker, UINT64 base_ns, UINT64 interval_ns,
                  UINT64 frames)
{
    UINT64 ts = base_ns;
    for (UINT64 i = 0ULL; i < frames; ++i) {
        ts = base_ns + interval_ns * i;
        dagu_disp_fps_tracker_record(tracker, ts);
    }
    return ts;
}

void TestEmptyState()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    sample.fps = 999u; /* 采样必须覆盖输出，而不是让旧值残留 */
    dagu_disp_fps_tracker_sample(&tracker, 1000000000ULL, &sample);
    CHECK(sample.count == 0ULL);
    CHECK(sample.fps == 0ULL);
    CHECK(sample.frame_us == 0ULL);
    CHECK(sample.oldest_ns == 0ULL);
    CHECK(sample.newest_ns == 0ULL);

    /* 空指针保护。 */
    dagu_disp_fps_tracker_record(nullptr, 1234ULL);
    dagu_disp_fps_tracker_sample(nullptr, 1234ULL, &sample);
    CHECK(sample.fps == 0ULL && sample.frame_us == 0ULL);
}

void TestSteady60Hz()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 interval = 16666667ULL;
    const UINT64 last = FeedFrames(&tracker, 100000000000ULL, interval, 120ULL);

    dagu_disp_fps_tracker_sample(&tracker, last, &sample);
    CHECK(sample.fps >= 59ULL && sample.fps <= 61ULL);
    CHECK(sample.frame_us >= 16500ULL && sample.frame_us <= 16800ULL);
    CHECK(sample.newest_ns == last);
    CHECK(sample.count >= 59ULL && sample.count <= 61ULL);
}

void TestSteady120HzRingWrap()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 interval = 8333333ULL;
    const UINT64 last = FeedFrames(&tracker, 200000000000ULL, interval, 300ULL);

    /* 300 帧 > 256 槽：确认环形缓冲区确实回绕了。 */
    CHECK(__atomic_load_n(&tracker.write_seq, __ATOMIC_RELAXED) == 300ULL);

    dagu_disp_fps_tracker_sample(&tracker, last, &sample);
    CHECK(sample.fps >= 119ULL && sample.fps <= 121ULL);
    CHECK(sample.frame_us >= 8250ULL && sample.frame_us <= 8420ULL);
    CHECK(sample.newest_ns == last);
    CHECK(sample.count <= 256ULL);
    CHECK(sample.fps <= 256ULL); /* 绝不虚高到几千 FPS */
}

void TestBurstThenIdle()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 last = FeedFrames(&tracker, 300000000000ULL, 16666667ULL, 30ULL);

    dagu_disp_fps_tracker_sample(&tracker, last + 1100000000ULL, &sample);
    CHECK(sample.count == 0ULL);
    CHECK(sample.fps == 0ULL);
    CHECK(sample.frame_us == 0ULL);
    CHECK(sample.newest_ns == 0ULL);
    CHECK(sample.oldest_ns == 0ULL);
}

void TestSingleFrameBoundary()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 ts = 50000000000ULL;
    dagu_disp_fps_tracker_record(&tracker, ts);

    dagu_disp_fps_tracker_sample(&tracker, ts, &sample);
    CHECK(sample.count == 1ULL);
    CHECK(sample.fps == 1ULL);
    CHECK(sample.frame_us == 0ULL);

    /* 恰好 1 s：仍在窗口内；1 ns 之后：滑出窗口归 0。 */
    dagu_disp_fps_tracker_sample(&tracker, ts + 1000000000ULL, &sample);
    CHECK(sample.count == 1ULL);
    CHECK(sample.fps == 1ULL);
    CHECK(sample.frame_us == 0ULL);

    dagu_disp_fps_tracker_sample(&tracker, ts + 1000000001ULL, &sample);
    CHECK(sample.count == 0ULL);
    CHECK(sample.fps == 0ULL);
    CHECK(sample.frame_us == 0ULL);
}

void TestBackwardsClock()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 first = 90000000000ULL;
    const UINT64 last = FeedFrames(&tracker, first, 8333333ULL, 10ULL);

    /* now 早于最新帧：ts > now，必须提前停止且无下溢/除零。 */
    dagu_disp_fps_tracker_sample(&tracker, last - 1ULL, &sample);
    CHECK(sample.count == 0ULL);
    CHECK(sample.fps == 0ULL);
    CHECK(sample.frame_us == 0ULL);

    dagu_disp_fps_tracker_sample(&tracker, first, &sample);
    CHECK(sample.count == 0ULL);
    CHECK(sample.fps == 0ULL);
    CHECK(sample.frame_us == 0ULL);
}

void TestStaleFramesDroppedAfterIdle()
{
    DaguDispFpsTracker tracker{};
    DaguDispFpsSample sample{};
    const UINT64 old_last = FeedFrames(&tracker, 400000000000ULL, 16666667ULL, 60ULL);

    /* 静止 5 s 后恢复出帧 30 帧（120 Hz）：旧窗口帧不得混入。 */
    const UINT64 new_last =
        FeedFrames(&tracker, old_last + 5000000000ULL, 8333333ULL, 30ULL);
    dagu_disp_fps_tracker_sample(&tracker, new_last, &sample);
    CHECK(sample.count == 30ULL);
    CHECK(sample.fps == 30ULL);
    CHECK(sample.frame_us >= 8250ULL && sample.frame_us <= 8420ULL);
}

/* ---- HWMonitor 节点契约（真实注册中心） ---- */

UINT64 gNodeFps = 120ULL;
UINT64 gNodeFrameUs = 8333ULL;
UINT64 gNodeRetire = 1234ULL;

BOOL PullFps(VOID *, UINT64 *out)
{
    *out = gNodeFps;
    return true;
}

BOOL PullFrameUs(VOID *, UINT64 *out)
{
    *out = gNodeFrameUs;
    return true;
}

BOOL PullRetire(VOID *, UINT64 *out)
{
    *out = gNodeRetire;
    return true;
}

void TestNodeRegistrationContract()
{
    /* 注册中心拒绝条件：strlen(path) >= HW_MON_MAX_PATH / group >= MAX_GROUP / unit >= MAX_UNIT */
    CHECK((sizeof(DAGU_DISP_NODE_FPS_PATH) - 1u) < HW_MON_MAX_PATH);
    CHECK((sizeof(DAGU_DISP_NODE_FRAME_US_PATH) - 1u) < HW_MON_MAX_PATH);
    CHECK((sizeof(DAGU_DISP_NODE_RETIRE_PATH) - 1u) < HW_MON_MAX_PATH);
    CHECK((sizeof(DAGU_DISP_NODE_GROUP) - 1u) < HW_MON_MAX_GROUP);
    CHECK((sizeof(DAGU_DISP_NODE_FPS_UNIT) - 1u) < HW_MON_MAX_UNIT);
    CHECK((sizeof(DAGU_DISP_NODE_FRAME_US_UNIT) - 1u) < HW_MON_MAX_UNIT);

    hw_mon_registry_reset();

    struct NodeSpec {
        const CHAR8 *path;
        const CHAR8 *unit;
        UINT32 level;
        HwMonReadU64Fn fn;
    };
    const NodeSpec nodes[] = {
        {DAGU_DISP_NODE_FPS_PATH, DAGU_DISP_NODE_FPS_UNIT, HW_MON_LVL_BASIC, &PullFps},
        {DAGU_DISP_NODE_FRAME_US_PATH, DAGU_DISP_NODE_FRAME_US_UNIT, HW_MON_LVL_BASIC,
         &PullFrameUs},
        {DAGU_DISP_NODE_RETIRE_PATH, "", HW_MON_LVL_DETAIL, &PullRetire},
    };
    for (UINTN i = 0u; i < sizeof(nodes) / sizeof(nodes[0]); ++i) {
        HwMonNodeDesc desc{};
        desc.path = nodes[i].path;
        desc.group = DAGU_DISP_NODE_GROUP;
        desc.unit = nodes[i].unit;
        desc.kind = HW_MON_PULL;
        desc.level = nodes[i].level;
        desc.read_u64_fn = nodes[i].fn;
        CHECK(hw_mon_register(&desc));
    }
    CHECK(hw_mon_node_count() == 3u);
    CHECK(hw_mon_get_mask(DAGU_DISP_NODE_GROUP) == HW_MON_LVL_BASIC);

    UINT64 value = 0ULL;
    CHECK(hw_mon_read_u64(DAGU_DISP_NODE_FPS_PATH, &value) && value == gNodeFps);
    CHECK(hw_mon_read_u64(DAGU_DISP_NODE_FRAME_US_PATH, &value) && value == gNodeFrameUs);
    /* retire_count 是 DETAIL，默认掩码关闭 -> path 读取被拒，force 读取可用。 */
    CHECK(!hw_mon_read_u64(DAGU_DISP_NODE_RETIRE_PATH, &value));
    CHECK(hw_mon_read_u64_force(DAGU_DISP_NODE_RETIRE_PATH, &value) && value == gNodeRetire);
}

}  // namespace

int main()
{
    TestEmptyState();
    TestSteady60Hz();
    TestSteady120HzRingWrap();
    TestBurstThenIdle();
    TestSingleFrameBoundary();
    TestBackwardsClock();
    TestStaleFramesDroppedAfterIdle();
    TestNodeRegistrationContract();

    std::printf("dagu-display-fps-tracker: %llu checks, %llu failures\n",
                (unsigned long long)gChecks, (unsigned long long)gFailures);
    return gFailures == 0u ? 0 : 1;
}
