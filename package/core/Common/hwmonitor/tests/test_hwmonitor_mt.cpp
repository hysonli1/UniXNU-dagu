/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/core/Common/hwmonitor/tests/test_hwmonitor_mt.cpp —— 真多线程并发压测。
 *
 * 这是 HWMonitor v3 的核心卖点（per-slot SeqLock + 句柄 generation + 结构锁分离）的硬门禁：
 * 只要并发路径出现一次撕裂、错值、旧句柄误写、或死锁，这里就会红。
 *
 * 拓扑（全部是真 std::thread，不是模拟）：
 *   - 4 个读线程：句柄读 + 路径读 + 全表 hw_mon_read/format_kv；
 *   - 2 个写线程：单写者槽（multi_writer=0）+ 多写者槽（multi_writer=1）+ 字符串槽 + i64 槽；
 *   - 1 个注册线程：同一个 path 反复 register/unregister（槽位复用 → generation 翻新），
 *     每次都用旧句柄尝试 publish，必须**永远失败**；
 *   - 1 个看门狗线程：超时还不收敛就判定死锁（_exit(3)），让门禁不会挂住。
 *
 * 断言（全部硬断言，任何一条为 0 才通过）：
 *   - 撕裂读 == 0：u64 的 (高 32 位, 低 32 位) 必须相等；i64 取反后同样成立；
 *   - 字符串撕裂 == 0：64 字节全是同一个字符；
 *   - 旧句柄误写 == 0：unregister 之后 publish 必须返回 FALSE；
 *   - 活句柄写失败 == 0：已注册且掩码打开的槽 publish 必须返回 TRUE；
 *   - 死锁 == 0：看门狗不响。
 *
 * 由 tests/run-host-tests.sh 编译（-DHW_MONITOR_HOST_TEST、C++20、-Werror、-pthread）。
 */
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"
#include "hwmonitor/core/HwMonText.h"

namespace {

/* 迭代规模：整套在开发机上跑 ~1-3 秒；CI 慢机器也不会超过看门狗 180 s。 */
constexpr UINT32 kReaderThreads = 4u;
constexpr UINT32 kReaderIters = 120000u;
constexpr UINT32 kWriterIters = 150000u;
constexpr UINT32 kChurnIters = 20000u;
constexpr UINT32 kSlowEvery = 512u; /* 全表读/格式化每 512 次才做一次（它们扫 128 槽） */

constexpr UINT32 kStrLen = 64u;

/* ---- 被观测的槽 ---------------------------------------------------------- */
HwMonHandle gSingleHandle;  /* multi_writer=0：只有 writer A 写 */
HwMonHandle gMultiHandle;   /* multi_writer=1：writer B 与 C 同时写 */
HwMonHandle gStrHandle;     /* multi_writer=1：字符串，读侧查 64 个相同字符 */
HwMonHandle gI64Handle;     /* multi_writer=1：负数 */
const char *const kSinglePath = "mt.u64.single";
const char *const kMultiPath = "mt.u64.multi";
const char *const kStrPath = "mt.str.multi";
const char *const kI64Path = "mt.i64.multi";
const char *const kChurnPath = "mt.churn";

/* ---- 统计（原子，避免自己引入数据竞争） -------------------------------- */
std::atomic<long> gReadOk{0};
std::atomic<long> gReads{0};
std::atomic<long> gTornReads{0};
std::atomic<long> gBusyReads{0};
std::atomic<long> gRcEstale{0};
std::atomic<long> gRcEnoent{0};
std::atomic<long> gRcOther{0};
std::atomic<long> gStrTorn{0};
std::atomic<long> gUnexpectedRc{0};
std::atomic<long> gPublishOk{0};
std::atomic<long> gLivePublishFail{0};
std::atomic<long> gChurnRegistered{0};
std::atomic<long> gChurnRegFail{0};
std::atomic<long> gChurnUnregFail{0};
std::atomic<long> gChurnStaleWrite{0};   /* 旧句柄写成功 = 严重 BUG */
std::atomic<long> gChurnLiveRead{0};
std::atomic<long> gChurnNotReady{0}; /* 刚注册未 publish：ESTALE 合法 */
std::atomic<long> gSlowOps{0};
std::atomic<bool> gStop{false};
std::atomic<bool> gFinished{false};

/* 32 位模式：高半 == 低半。撕裂读必然破坏这个不变式。 */
UINT64 Pattern(UINT32 k)
{
    const UINT64 v = static_cast<UINT64>(k);
    return (v << 32) | v;
}

BOOL PatternValid(UINT64 v)
{
    return (v >> 32) == (v & 0xFFFFFFFFULL);
}

void FillPatternString(CHAR8 *buf, UINTN cap, UINT32 k)
{
    const CHAR8 c = static_cast<CHAR8>('a' + (k % 26u));
    for (UINTN i = 0; i + 1u < cap; ++i) buf[i] = c;
    buf[cap - 1u] = '\0';
}

BOOL PatternStringValid(const CHAR8 *s)
{
    const UINTN n = HwMonStrLen(s);
    if (n != kStrLen) return false;
    for (UINTN i = 1; i < n; ++i) {
        if (s[i] != s[0]) return false;
    }
    return true;
}

/* 读一个 u64 槽并校验。
 *
 * 三个结果分开统计，因为它们的含义完全不同：
 *   - OK + 模式错   → 撕裂（不可接受，硬断言 0）；
 *   - EBUSY         → 本槽 64 次 SeqLock 重试耗尽；6 个线程互抢同一槽时这是**合法**结果，
 *                     真实消费者下一帧再读即可。只要求"占比很小"，不要求 0；
 *   - 其它错误码    → 契约违背（节点明明注册着且掩码开着），硬断言 0。 */
void VerifyU64(HwMonHandle handle, BOOL expectPresent)
{
    UINT64 v = 0u;
    const INT32 rc = hw_mon_read_handle_u64(handle, 0u, &v, nullptr);
    ++gReads;
    if (rc == HW_MON_OK) {
        ++gReadOk;
        if (!PatternValid(v)) ++gTornReads;
        return;
    }
    if (rc == HW_MON_EBUSY) {
        ++gBusyReads;
        return;
    }
    if (rc == HW_MON_ESTALE) ++gRcEstale;
    else if (rc == HW_MON_ENOENT) ++gRcEnoent;
    else ++gRcOther;
    if (expectPresent) ++gUnexpectedRc;
}

/* i64 槽单独校验：pub 的值是 -Pattern(k)，取反回幅值再看高半==低半。 */
void VerifyI64(HwMonHandle handle, BOOL expectPresent)
{
    INT64 iv = 0;
    const INT32 rc = hw_mon_read_handle_i64(handle, 0u, &iv, nullptr);
    ++gReads;
    if (rc == HW_MON_OK) {
        ++gReadOk;
        const UINT64 mag = ~static_cast<UINT64>(iv) + 1ULL;
        if (iv > 0 || !PatternValid(mag)) ++gTornReads;
        return;
    }
    if (rc == HW_MON_EBUSY) {
        ++gBusyReads;
        return;
    }
    if (rc == HW_MON_ESTALE) ++gRcEstale;
    else if (rc == HW_MON_ENOENT) ++gRcEnoent;
    else ++gRcOther;
    if (expectPresent) ++gUnexpectedRc;
}

/* ------------------------------------------------------------------ 读线程 -- */
void ReaderThread()
{
    for (UINT32 i = 0; i < kReaderIters && !gStop.load(std::memory_order_relaxed); ++i) {
        VerifyU64(gSingleHandle, true);
        VerifyU64(gMultiHandle, true);
        VerifyI64(gI64Handle, true);

        /* 字符串槽：64 个相同字符，一个字读错就是撕裂。TSV 是
         * "path\tgroup\tunit\tvalue\n"，取第 4 列。 */
        {
            CHAR8 text[256];
            const UINTN n = hw_mon_read(kStrPath, text, sizeof(text));
            if (n > 0u) {
                std::string line(text);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
                    line.pop_back();
                }
                std::string field;
                UINT32 col = 0u;
                for (size_t i = 0; i <= line.size(); ++i) {
                    if (i == line.size() || line[i] == '\t') {
                        if (col == 3u) break;
                        field.clear();
                        ++col;
                        continue;
                    }
                    field.push_back(line[i]);
                }
                if (col == 3u && !PatternStringValid(field.c_str())) ++gStrTorn;
            }
        }

        /* 路径读（走无锁表扫描 + 快照）。 */
        {
            UINT64 pv = 0u;
            const INT32 rc = hw_mon_read_u64_fresh(kMultiPath, 0u, &pv, nullptr);
            if (rc == HW_MON_OK) {
                if (!PatternValid(pv)) ++gTornReads;
            } else if (rc == HW_MON_EBUSY) {
                ++gBusyReads;
            } else {
                if (rc == HW_MON_ESTALE) ++gRcEstale;
                else if (rc == HW_MON_ENOENT) ++gRcEnoent;
                else ++gRcOther;
                ++gUnexpectedRc;
            }
        }
        {
            INT64 iv = 0;
            const INT32 rc = hw_mon_read_i64_fresh(kI64Path, 0u, &iv, nullptr);
            if (rc == HW_MON_OK) {
                const UINT64 mag = ~static_cast<UINT64>(iv) + 1ULL;
                if (iv > 0 || !PatternValid(mag)) ++gTornReads;
            } else if (rc == HW_MON_EBUSY) {
                ++gBusyReads;
            } else {
                if (rc == HW_MON_ESTALE) ++gRcEstale;
                else if (rc == HW_MON_ENOENT) ++gRcEnoent;
                else ++gRcOther;
                ++gUnexpectedRc;
            }
        }

        /* BOOL 形态的便捷读取（同样语义，只是吞掉了错误码）。 */
        {
            UINT64 bv = 0u;
            if (hw_mon_read_u64(kSinglePath, &bv)) {
                if (!PatternValid(bv)) ++gTornReads;
            } else {
                ++gBusyReads; /* 只有 EBUSY/ESTALE 会走到这里，两者都算"下次再读" */
            }
        }

        /* churn 槽：注册线程会反复注销/注册，这里允许 ENOENT。 */
        {
            UINT64 cv = 0u;
            const INT32 rc = hw_mon_read_u64_fresh(kChurnPath, 0u, &cv, nullptr);
            if (rc == HW_MON_OK) {
                ++gChurnLiveRead;
                if (!PatternValid(cv)) ++gTornReads;
            } else if (rc == HW_MON_ENOENT) {
                /* 正常：此刻已被注销 */
            } else if (rc == HW_MON_EBUSY) {
                ++gBusyReads;
            } else if (rc == HW_MON_ESTALE) {
                /* 正常：刚注册还没第一次 publish（valid==0），或刚好被 invalidate。 */
                ++gChurnNotReady;
            } else {
                ++gUnexpectedRc;
            }
        }

        /* 偶发的全表读：证明批量路径与并发结构变更共存不崩、不撕裂。 */
        if ((i % kSlowEvery) == 0u) {
            CHAR8 big[32 * 1024];
            (VOID)hw_mon_read(nullptr, big, sizeof(big));
            (VOID)hw_mon_list(nullptr, big, sizeof(big));
            (VOID)hw_mon_format_kv(big, sizeof(big));
            ++gSlowOps;
        }
    }
}

/* ------------------------------------------------------------------ 写线程 -- */
void WriterSingle()
{
    for (UINT32 i = 0; i < kWriterIters && !gStop.load(std::memory_order_relaxed); ++i) {
        if (hw_mon_publish_u64(gSingleHandle, Pattern(i))) {
            ++gPublishOk;
        } else {
            ++gLivePublishFail;
        }
    }
}

void WriterMulti(UINT32 base)
{
    for (UINT32 i = 0; i < kWriterIters && !gStop.load(std::memory_order_relaxed); ++i) {
        const UINT32 k = base + i;
        if (!hw_mon_publish_u64(gMultiHandle, Pattern(k))) ++gLivePublishFail;

        if (!hw_mon_publish_i64(gI64Handle, -static_cast<INT64>(Pattern(k)))) ++gLivePublishFail;

        CHAR8 text[kStrLen + 1u];
        FillPatternString(text, sizeof(text), k);
        if (!hw_mon_publish_str(gStrHandle, text)) ++gLivePublishFail;

        if ((i % 7u) == 0u) {
            if (!hw_mon_handle_enabled(gMultiHandle)) ++gLivePublishFail;
        }
    }
}

/* -------------------------------------------------------------- 注册/注销 -- */
void ChurnThread()
{
    HwMonHandle previous = HW_MON_INVALID_HANDLE;
    for (UINT32 i = 0; i < kChurnIters && !gStop.load(std::memory_order_relaxed); ++i) {
        HwMonValueDesc desc{};
        desc.path = kChurnPath;
        desc.group = "mt";
        desc.unit = "";
        desc.kind = HW_MON_U64;
        desc.level = HW_MON_LVL_BASIC;
        desc.multi_writer = 1u;
        const HwMonHandle h = hw_mon_register_value(&desc);
        if (h == HW_MON_INVALID_HANDLE) {
            ++gChurnRegFail;
            ++gUnexpectedRc;
            continue;
        }
        ++gChurnRegistered;
        if (!hw_mon_publish_u64(h, Pattern(i))) ++gLivePublishFail;

        /* 旧句柄（上一个 generation）必须已经失效：写成功就是严重 BUG。 */
        if (previous != HW_MON_INVALID_HANDLE) {
            if (hw_mon_publish_u64(previous, 0u)) ++gChurnStaleWrite;
            if (hw_mon_handle_enabled(previous)) ++gChurnStaleWrite;
            UINT64 v = 0u;
            if (hw_mon_read_handle_u64(previous, 0u, &v, nullptr) == HW_MON_OK) {
                ++gChurnStaleWrite; /* 旧句柄读到值 = generation 没生效 */
            }
        }

        /* 交替用句柄与路径注销，两条结构路径都压到。 */
        if ((i & 1u) != 0u) {
            if (!hw_mon_unregister_handle(h)) {
                ++gChurnUnregFail;
                ++gUnexpectedRc;
            }
        } else {
            if (!hw_mon_unregister(kChurnPath)) {
                ++gChurnUnregFail;
                ++gUnexpectedRc;
            }
        }
        /* 注销之后同一个句柄绝不能再写进去。 */
        if (hw_mon_publish_u64(h, 1u)) ++gChurnStaleWrite;
        previous = h;
    }
}

/* ------------------------------------------------------------------ 看门狗 -- */
void WatchdogThread()
{
    for (int i = 0; i < 1800; ++i) { /* 180 s，10 ms 一跳 */
        if (gFinished.load(std::memory_order_acquire)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr, "test_hwmonitor_mt: DEADLOCK suspected (no progress in 180 s)\n");
    std::fflush(stderr);
    _exit(3);
}

/* 打印一个计数；`must_be_zero` 时非零即失败。 */
void Report(const char *name, long value, bool must_be_zero, long *fails)
{
    if (must_be_zero && value != 0) {
        std::fprintf(stderr, "FAIL: %s = %ld (must be 0)\n", name, value);
        ++*fails;
    }
    std::printf("  %-22s %ld\n", name, value);
}

} /* namespace */

int main()
{
    hw_mon_registry_reset();
    /* 真时钟：新鲜度窗口不参与本测试（max_age_ms=0），但 updated_us 要走真实时钟，
     * 这样"读侧不阻塞写侧"是被真实时间尺度检验的。 */
    hw_mon_set_clock_for_test(nullptr);
    (VOID)hw_mon_set_mask(nullptr, HW_MON_LVL_ALL);

    HwMonValueDesc single{};
    single.path = kSinglePath;
    single.group = "mt";
    single.unit = "";
    single.kind = HW_MON_U64;
    single.level = HW_MON_LVL_BASIC;
    single.multi_writer = 0u;
    gSingleHandle = hw_mon_register_value(&single);

    HwMonValueDesc multi = single;
    multi.path = kMultiPath;
    multi.multi_writer = 1u;
    gMultiHandle = hw_mon_register_value(&multi);

    HwMonValueDesc str = single;
    str.path = kStrPath;
    str.kind = HW_MON_STR;
    str.multi_writer = 1u;
    gStrHandle = hw_mon_register_value(&str);

    HwMonValueDesc i64 = single;
    i64.path = kI64Path;
    i64.kind = HW_MON_I64;
    i64.multi_writer = 1u;
    gI64Handle = hw_mon_register_value(&i64);

    if (gSingleHandle == HW_MON_INVALID_HANDLE || gMultiHandle == HW_MON_INVALID_HANDLE ||
        gStrHandle == HW_MON_INVALID_HANDLE || gI64Handle == HW_MON_INVALID_HANDLE) {
        std::fprintf(stderr, "FAIL: setup registration failed\n");
        return 1;
    }
    /* 先给每个槽一个合法初值，免得读线程在第一次写之前就报"没有可信读数"。 */
    (VOID)hw_mon_publish_u64(gSingleHandle, Pattern(0u));
    (VOID)hw_mon_publish_u64(gMultiHandle, Pattern(0u));
    (VOID)hw_mon_publish_i64(gI64Handle, -static_cast<INT64>(Pattern(0u)));
    {
        CHAR8 text[kStrLen + 1u];
        FillPatternString(text, sizeof(text), 0u);
        (VOID)hw_mon_publish_str(gStrHandle, text);
    }

    std::printf("test_hwmonitor_mt: 4 readers x %u, 2 writers x %u, 1 churn x %u\n",
                static_cast<unsigned>(kReaderIters), static_cast<unsigned>(kWriterIters),
                static_cast<unsigned>(kChurnIters));

    const auto started = std::chrono::steady_clock::now();
    std::thread watchdog(WatchdogThread);
    watchdog.detach();

    std::vector<std::thread> threads;
    for (UINT32 i = 0; i < kReaderThreads; ++i) threads.emplace_back(ReaderThread);
    threads.emplace_back(WriterSingle);
    threads.emplace_back(WriterMulti, 0u);
    threads.emplace_back(WriterMulti, 0x40000000u); /* 两个写者用错开的值域 */
    threads.emplace_back(ChurnThread);

    for (auto &t : threads) t.join();
    gFinished.store(true, std::memory_order_release);

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();

    long fails = 0;
    std::printf("  ---- results (%lld ms) ----\n", static_cast<long long>(elapsed));
    Report("reads", gReads.load(), false, &fails);
    Report("reads_ok", gReadOk.load(), false, &fails);
    Report("torn_reads", gTornReads.load(), true, &fails);
    Report("busy_reads(EBUSY)", gBusyReads.load(), false, &fails);
    Report("  estale", gRcEstale.load(), false, &fails);
    Report("  enoent", gRcEnoent.load(), false, &fails);
    Report("  other", gRcOther.load(), false, &fails);
    Report("str_torn", gStrTorn.load(), true, &fails);
    Report("unexpected_rc", gUnexpectedRc.load(), true, &fails);
    Report("live_publish_fail", gLivePublishFail.load(), true, &fails);
    Report("churn_stale_write", gChurnStaleWrite.load(), true, &fails);
    Report("publish_ok", gPublishOk.load(), false, &fails);
    Report("churn_registered", gChurnRegistered.load(), false, &fails);
    Report("  churn_reg_fail", gChurnRegFail.load(), false, &fails);
    Report("  churn_unreg_fail", gChurnUnregFail.load(), false, &fails);
    Report("churn_live_reads", gChurnLiveRead.load(), false, &fails);
    Report("  churn_not_ready", gChurnNotReady.load(), false, &fails);
    Report("slow_full_table_ops", gSlowOps.load(), false, &fails);

    /* 硬性下限：证明压测真的跑了（不是空转）。 */
    if (gPublishOk.load() < static_cast<long>(kWriterIters)) {
        std::fprintf(stderr, "FAIL: single-writer publishes = %ld < %u\n", gPublishOk.load(),
                     static_cast<unsigned>(kWriterIters));
        ++fails;
    }
    if (gChurnRegistered.load() != static_cast<long>(kChurnIters)) {
        std::fprintf(stderr, "FAIL: churn registrations = %ld != %u\n", gChurnRegistered.load(),
                     static_cast<unsigned>(kChurnIters));
        ++fails;
    }
    if (gChurnLiveRead.load() == 0) {
        std::fprintf(stderr, "FAIL: churn slot was never observed alive by readers\n");
        ++fails;
    }
    /* EBUSY 是合法的"下次再读"，但必须是极少数：超过 2% 说明重试预算或写者太霸道。 */
    if (gBusyReads.load() > gReads.load() / 50) {
        std::fprintf(stderr, "FAIL: EBUSY reads = %ld > 2%% of %ld\n", gBusyReads.load(),
                     gReads.load());
        ++fails;
    }
    if (gReads.load() == 0) {
        std::fprintf(stderr, "FAIL: no reads happened\n");
        ++fails;
    }
    if (gSlowOps.load() == 0) {
        std::fprintf(stderr, "FAIL: no full-table reads happened\n");
        ++fails;
    }

    if (fails != 0) {
        std::fprintf(stderr, "test_hwmonitor_mt: %ld failure(s)\n", fails);
        return 1;
    }
    std::printf("test_hwmonitor_mt: ok (0 torn, 0 stale writes, no deadlock)\n");
    return 0;
}
