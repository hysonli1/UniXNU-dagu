/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/core/Common/hwmonitor/tests/test_hwmonitor.cpp —— HWMonitor v3 宿主单测。
 *
 * 覆盖（对应交付契约）：
 *   - 值槽：register_value 取句柄 / publish u64+i64+str / 句柄与路径读取 / 覆盖注册
 *   - 句柄：低 12 位槽号 + 高 20 位 generation；注销与槽位复用后旧句柄零误写/零脏读
 *   - 新鲜度：注入时钟，max_age_ms==0 只看 valid，超窗 / invalidate → HW_MON_ESTALE
 *   - Pull 节点：read_fn / read_u64_fn、回调在锁外可重入、文本转义、unregister 后不再调用
 *   - TSV：目录列、值转义、前缀过滤、容量截断、STATS KV
 *   - 掩码：per-group、publish 关闭即 no-op、read 跳过、list 仍列出
 *   - 写节点：RW/权限/掩码/范围错误码
 *   - KlogRing：两个 reader 独立游标、回绕、落后丢字节、NUL 空洞跳过、seek-only、tail
 *   - 日志中心：内建 klog、可插拔源注册/移除/满槽、读取
 *   - `hwmon.*` 控制台：list/read/logs/log/mask/write/help，且不认领 `mon.*`
 *   - HUD：完全通过注册中心取数，指标与像素都能验证
 *
 * 由 tests/run-host-tests.sh 编译（-DHW_MONITOR_HOST_TEST、C++20、-Werror、0 静态构造器）。
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonLogHub.h"
#include "hwmonitor/core/HwMonRegistry.h"
#include "hwmonitor/core/HwMonText.h"
#include "hwmonitor/core/KlogRing.h"
#include "hwmonitor/hud/DaguHud.h"

namespace {

int gFails = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);   \
            ++gFails;                                                                \
        }                                                                            \
    } while (0)

#define CHECK_TEXT(got, want)                                                              \
    do {                                                                                   \
        const std::string g_ = (got);                                                      \
        const std::string w_ = (want);                                                     \
        if (g_ != w_) {                                                                    \
            std::fprintf(stderr, "FAIL [%s:%d]: got <%s> want <%s>\n", __FILE__, __LINE__,  \
                         g_.c_str(), w_.c_str());                                          \
            ++gFails;                                                                      \
        }                                                                                  \
    } while (0)

bool Contains(const std::string &hay, const char *needle)
{
    return hay.find(needle) != std::string::npos;
}

void CaptureOut(VOID *ctx, const CHAR8 *str)
{
    static_cast<std::string *>(ctx)->append(str);
}

/* 测试时钟：单一全局微秒计数器，测试里直接改。 */
UINT64 gClockUs = 1000000ULL;
UINT64 TestClockUs(VOID) { return gClockUs; }

HwMonHandle RegisterValue(const char *path, const char *group, const char *unit, HwMonKind kind,
                          UINT32 level, UINT8 multi_writer)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = kind;
    desc.level = level;
    desc.multi_writer = multi_writer;
    return hw_mon_register_value(&desc);
}

/* ------------------------------------------------------------------ 值槽 ----- */

void TestValues()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    CHECK(hw_mon_node_count() == 0u);

    const HwMonHandle h = RegisterValue("a.b", "grp", "u", HW_MON_U64, 0u, 0u);
    CHECK(h != HW_MON_INVALID_HANDLE);
    /* 句柄编码：低 12 位是槽号+1，高 20 位是 generation（首次注册从 1 开始）。 */
    CHECK((h & 0xFFFu) == 1u);
    CHECK((h >> 12) == 1u);
    CHECK(hw_mon_handle_enabled(h));
    /* 注册后还没发布：不可读（没有可信读数）。 */
    UINT64 v = 0u;
    CHECK(!hw_mon_read_u64("a.b", &v));
    CHECK(hw_mon_read_handle_u64(h, 0u, &v, nullptr) == HW_MON_ESTALE);

    CHECK(hw_mon_publish_u64(h, 42u));
    CHECK(hw_mon_read_u64("a.b", &v) && v == 42u);
    CHECK(hw_mon_read_handle_u64(h, 0u, &v, nullptr) == HW_MON_OK && v == 42u);

    /* 同 path 覆盖注册：不新占槽，但 generation 前进 → 旧句柄立刻失效。 */
    const HwMonHandle h2 = RegisterValue("a.b", "grp", "u", HW_MON_U64, 0u, 0u);
    CHECK(h2 != HW_MON_INVALID_HANDLE);
    CHECK(h2 != h);
    CHECK(hw_mon_node_count() == 1u);
    CHECK((h2 & 0xFFFu) == (h & 0xFFFu));
    CHECK(!hw_mon_publish_u64(h, 7u));
    CHECK(!hw_mon_handle_enabled(h));
    CHECK(hw_mon_read_handle_u64(h, 0u, &v, nullptr) == HW_MON_ESTALE);
    CHECK(hw_mon_publish_u64(h2, 43u));
    CHECK(hw_mon_read_u64("a.b", &v) && v == 43u);

    /* i64 / 字符串。 */
    const HwMonHandle hi = RegisterValue("a.i", "grp", "ms", HW_MON_I64, 0u, 0u);
    CHECK(hi != HW_MON_INVALID_HANDLE);
    CHECK(hw_mon_publish_i64(hi, -7));
    INT64 si = 0;
    CHECK(hw_mon_read_i64("a.i", &si) && si == -7);
    CHECK(hw_mon_read_i64_fresh("a.i", 0u, &si, nullptr) == HW_MON_OK && si == -7);

    char buf[4096];
    CHECK(hw_mon_read("a.i", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(buf, "a.i\tgrp\tms\t-7\n");

    CHECK(hw_mon_register_str("a.s", "grp", "", 0u, "hello"));
    CHECK(hw_mon_read("a.s", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(buf, "a.s\tgrp\t\thello\n");
    /* 字符串节点按十进制解析给 read_i64/read_u64。 */
    CHECK(hw_mon_update_str("a.s", "grp", "", "123"));
    CHECK(hw_mon_read_u64("a.s", &v) && v == 123u);

    /* 目录 / KV / 计数 */
    CHECK(hw_mon_list(nullptr, buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "a.s\tgrp\t\tstr\tr\t1\t1\n"));
    CHECK(Contains(buf, "a.i\tgrp\tms\ti64\tr\t1\t1\n"));
    CHECK(hw_mon_format_kv(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "STATS v=3"));
    CHECK(Contains(buf, "a.b=43"));
    CHECK(hw_mon_node_count() == 3u);

    /* 非法句柄永不成功。 */
    CHECK(!hw_mon_handle_enabled(HW_MON_INVALID_HANDLE));
    CHECK(!hw_mon_publish_u64(HW_MON_INVALID_HANDLE, 1u));
    CHECK(!hw_mon_publish_i64(0xFFFFFFFFu, -1));
    CHECK(hw_mon_read_handle_u64(HW_MON_INVALID_HANDLE, 0u, &v, nullptr) == HW_MON_EINVAL);

    /* 非法入参 */
    CHECK(hw_mon_register_value(nullptr) == HW_MON_INVALID_HANDLE);
    HwMonValueDesc bad{};
    bad.path = "no.kind";
    bad.kind = HW_MON_PULL; /* 值槽不接受 PULL */
    CHECK(hw_mon_register_value(&bad) == HW_MON_INVALID_HANDLE);
    char longPath[HW_MON_MAX_PATH + 8];
    for (UINTN i = 0; i < sizeof(longPath) - 1u; ++i) longPath[i] = 'x';
    longPath[sizeof(longPath) - 1u] = '\0';
    CHECK(hw_mon_register_value(nullptr) == HW_MON_INVALID_HANDLE);
    CHECK(!hw_mon_update_u64(longPath, "g", "", 1u));
    CHECK(!hw_mon_register(nullptr));

    /* 注销：句柄与路径都失效，槽位可复用。 */
    CHECK(hw_mon_unregister("a.s"));
    CHECK(!hw_mon_unregister("a.s"));
    CHECK(!hw_mon_read_u64("a.s", &v));
    CHECK(hw_mon_node_count() == 2u);
    CHECK(hw_mon_unregister_handle(hi));
    CHECK(!hw_mon_unregister_handle(hi));
    CHECK(hw_mon_node_count() == 1u);

    /* REGRESSION: HW_MON_I64 负数在 STATS v=3 里必须是有符号十进制，不能写成 U64 补码
     * （-73 曾变成 18446744073709551543）。 */
    CHECK(hw_mon_update_i64("power.battery.current_ma", "power", "mA", -73));
    CHECK(hw_mon_format_kv(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "power.battery.current_ma=-73"));
    CHECK(!Contains(buf, "power.battery.current_ma=18446744073709551543"));
}

/* ------------------------------------------------------ 句柄 / generation ---- */

void TestHandleGeneration()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);

    /* 槽 0 反复注册/注销：每次 generation 都必须变化，旧句柄永不命中。 */
    HwMonHandle previous = HW_MON_INVALID_HANDLE;
    for (UINT32 round = 0; round < 64u; ++round) {
        char path[32];
        std::snprintf(path, sizeof(path), "gen.%u", static_cast<unsigned>(round));
        const HwMonHandle h = RegisterValue(path, "gen", "", HW_MON_U64, 0u, 0u);
        CHECK(h != HW_MON_INVALID_HANDLE);
        CHECK(h != previous);
        CHECK(hw_mon_publish_u64(h, 1000u + round));
        UINT64 v = 0u;
        CHECK(hw_mon_read_handle_u64(h, 0u, &v, nullptr) == HW_MON_OK && v == 1000u + round);
        if (previous != HW_MON_INVALID_HANDLE) {
            /* 旧句柄指向同一个槽，但 generation 已经不匹配：既不能写也不能读。 */
            CHECK(!hw_mon_publish_u64(previous, 0xDEADBEEFu));
            CHECK(!hw_mon_handle_enabled(previous));
            CHECK(hw_mon_read_handle_u64(previous, 0u, &v, nullptr) == HW_MON_ESTALE);
        }
        CHECK(hw_mon_unregister_handle(h));
        CHECK(!hw_mon_publish_u64(h, 1u)); /* 注销后继续 publish：拒绝 */
        previous = h;
    }
    CHECK(hw_mon_node_count() == 0u);

    /* 槽位被别的节点复用后，旧句柄读到的是"不存在"，而不是新节点的值。 */
    const HwMonHandle first = RegisterValue("reuse.a", "r", "", HW_MON_U64, 0u, 0u);
    CHECK(hw_mon_publish_u64(first, 111u));
    CHECK(hw_mon_unregister_handle(first));
    const HwMonHandle second = RegisterValue("reuse.b", "r", "", HW_MON_U64, 0u, 0u);
    CHECK(second != HW_MON_INVALID_HANDLE);
    CHECK(hw_mon_publish_u64(second, 222u));
    UINT64 v = 0u;
    CHECK(hw_mon_read_handle_u64(first, 0u, &v, nullptr) == HW_MON_ESTALE);
    CHECK(hw_mon_read_u64("reuse.b", &v) && v == 222u);
    CHECK(!hw_mon_read_u64("reuse.a", &v));
}

/* ----------------------------------------------------------------- 新鲜度 ---- */

void TestFreshness()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    gClockUs = 5000000ULL; /* 5 s */

    const HwMonHandle h = RegisterValue("fresh.v", "fresh", "", HW_MON_U64, 0u, 0u);
    CHECK(h != HW_MON_INVALID_HANDLE);
    CHECK(hw_mon_publish_u64(h, 7u));

    UINT64 v = 0u;
    UINT64 age = 999u;
    /* max_age_ms == 0：不看过期，只看 valid。 */
    CHECK(hw_mon_read_u64_fresh("fresh.v", 0u, &v, &age) == HW_MON_OK);
    CHECK(v == 7u);
    CHECK(age == 0u);

    /* 时钟前进 400 ms：窗口 500 ms 内仍然新鲜。 */
    gClockUs += 400000ULL;
    CHECK(hw_mon_read_u64_fresh("fresh.v", 500u, &v, &age) == HW_MON_OK);
    CHECK(age == 400u);
    CHECK(hw_mon_read_handle_u64(h, 500u, &v, &age) == HW_MON_OK);

    /* 再前进 400 ms（共 800 ms）：超过 500 ms 窗口 → ESTALE，但 age 仍如实回报。 */
    gClockUs += 400000ULL;
    age = 0u;
    CHECK(hw_mon_read_u64_fresh("fresh.v", 500u, &v, &age) == HW_MON_ESTALE);
    CHECK(age == 800u);
    CHECK(hw_mon_read_handle_u64(h, 500u, &v, &age) == HW_MON_ESTALE);
    /* 不检查过期时照样读得到。 */
    CHECK(hw_mon_read_u64_fresh("fresh.v", 0u, &v, nullptr) == HW_MON_OK && v == 7u);

    /* 重新发布 → 立刻回到新鲜。 */
    CHECK(hw_mon_publish_u64(h, 8u));
    CHECK(hw_mon_read_u64_fresh("fresh.v", 500u, &v, &age) == HW_MON_OK);
    CHECK(v == 8u && age == 0u);

    /* invalidate：值还在但不可信（ESTALE，即使 max_age_ms == 0）。 */
    gClockUs += 10000ULL;
    CHECK(hw_mon_invalidate_handle(h));
    CHECK(hw_mon_read_u64_fresh("fresh.v", 0u, &v, nullptr) == HW_MON_ESTALE);
    CHECK(!hw_mon_read_u64("fresh.v", &v));
    /* 路径强制读也一样要求 valid。 */
    CHECK(!hw_mon_read_u64_force("fresh.v", &v));
    /* 再发布一次恢复。 */
    CHECK(hw_mon_publish_u64(h, 9u));
    CHECK(hw_mon_read_u64_fresh("fresh.v", 0u, &v, nullptr) == HW_MON_OK && v == 9u);

    /* 同一毫秒内 age 不回退：时钟没走 → age == 0。 */
    CHECK(hw_mon_read_u64_fresh("fresh.v", 1u, &v, &age) == HW_MON_OK && age == 0u);
}

/* ---------------------------------------------------------------- Pull ------ */

UINT64 gPullCalls;
char gTextValue[64] = "hello-pull\r\n";

UINTN PullText(VOID *ctx, CHAR8 *buf, UINTN cap)
{
    (VOID)ctx;
    ++gPullCalls;
    /* 回调内部再调用注册中心（取值/发布 API）：只有"回调在锁外执行"才可能不自己等死。 */
    CHECK(hw_mon_update_u64("pull.seen", "grp", "", gPullCalls));
    UINT64 nested = 0u;
    CHECK(hw_mon_read_u64("pull.num", &nested));
    UINTN n = 0;
    while (gTextValue[n] != '\0' && n + 1u < cap) {
        buf[n] = gTextValue[n];
        ++n;
    }
    return n;
}

BOOL PullU64(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = 1234u;
    return true;
}

UINTN PullNumberText(VOID *ctx, CHAR8 *buf, UINTN cap)
{
    (VOID)ctx;
    const char *text = "-77";
    UINTN n = 0;
    while (text[n] != '\0' && n + 1u < cap) {
        buf[n] = text[n];
        ++n;
    }
    return n;
}

void TestPull()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    gPullCalls = 0u;

    /* 先注册 pull.num，让 PullText 回调里能反手读它。 */
    HwMonNodeDesc num{};
    num.path = "pull.num";
    num.group = "pull";
    num.unit = "MHz";
    num.kind = HW_MON_PULL;
    num.read_u64_fn = &PullU64;
    CHECK(hw_mon_register(&num));

    HwMonNodeDesc desc{};
    desc.path = "pull.text";
    desc.group = "pull";
    desc.unit = "";
    desc.kind = HW_MON_PULL;
    desc.read_fn = &PullText;
    CHECK(hw_mon_register(&desc));

    char buf[512];
    CHECK(hw_mon_read("pull.text", buf, sizeof(buf)) > 0u);
    /* Pull 节点的文本带引号并转义，保证 TSV 仍是行内一格。 */
    CHECK(Contains(buf, "\"hello-pull\""));
    CHECK(gPullCalls == 1u);
    UINT64 seen = 0u;
    CHECK(hw_mon_read_u64("pull.seen", &seen) && seen == 1u);

    /* 只给 read_u64_fn：数值读零格式化，且 hw_mon_read() 必须输出十进制数值（非 "-"）。 */
    UINT64 v = 0u;
    CHECK(hw_mon_read_u64("pull.num", &v) && v == 1234u);
    CHECK(hw_mon_read("pull.num", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(std::string(buf), "pull.num\tpull\tMHz\t1234\n");

    /* read_u64_fn 返回 false 时，hw_mon_read() 退回 "-"。 */
    HwMonNodeDesc numFail{};
    numFail.path = "pull.fail";
    numFail.group = "pull";
    numFail.kind = HW_MON_PULL;
    numFail.read_u64_fn = [](VOID *, UINT64 *) -> BOOL { return false; };
    CHECK(hw_mon_register(&numFail));
    CHECK(hw_mon_read("pull.fail", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(std::string(buf), "pull.fail\tpull\t\t-\n");

    /* 只给 read_fn 的数值节点：read_u64 退回解析文本（含负数）。 */
    HwMonNodeDesc textOnly{};
    textOnly.path = "pull.onlytext";
    textOnly.kind = HW_MON_PULL;
    textOnly.read_fn = &PullNumberText;
    CHECK(hw_mon_register(&textOnly));
    INT64 si = 0;
    CHECK(hw_mon_read_i64("pull.onlytext", &si) && si == -77);
    CHECK(hw_mon_read_u64("pull.onlytext", &v) && v == static_cast<UINT64>(-77));

    /* 覆写同一个 Pull 节点的回调（幂等更新，不新增槽）。 */
    const UINTN before = hw_mon_node_count();
    CHECK(hw_mon_register(&desc));
    CHECK(hw_mon_node_count() == before);

    /* Pull 节点没有句柄：句柄 API 对它无效（它不参与句柄发布）。 */
    CHECK(hw_mon_register_str("pull.handle", "pull", "", 0u, "x"));
    const HwMonHandle sh = RegisterValue("pull.handle2", "pull", "", HW_MON_STR, 0u, 0u);
    (VOID)sh;
    CHECK(hw_mon_read_handle_u64(HW_MON_INVALID_HANDLE, 0u, &v, nullptr) == HW_MON_EINVAL);

    /* 移除后回调不再被调用。 */
    CHECK(hw_mon_unregister("pull.text"));
    CHECK(!hw_mon_read_u64("pull.text", &v));
    const UINT64 callsAtRemove = gPullCalls;
    CHECK_TEXT(std::string(hw_mon_read("pull.text", buf, sizeof(buf)) ? buf : ""), "");
    CHECK(gPullCalls == callsAtRemove);
}

/* --------------------------------------------------------------- TSV/前缀 --- */

void TestTsvAndPrefix()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    CHECK(hw_mon_update_str("vpu.status", "vpu", "", "a\tb\nc\rd\\e"));
    CHECK(hw_mon_update_u64("vpu.opp", "vpu", "", 2u));
    CHECK(hw_mon_update_u64("cpu.0.mhz", "cpu", "MHz", 1517u));

    char buf[4096];
    CHECK(hw_mon_read(nullptr, buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "vpu.status\tvpu\t\ta\\tb\\nc\\rd\\\\e\n"));
    CHECK(Contains(buf, "vpu.opp\tvpu\t\t2\n"));

    CHECK(hw_mon_read("vpu.", buf, sizeof(buf)) > 0u);
    const std::string vpuOnly(buf);
    CHECK(Contains(vpuOnly, "vpu.opp"));
    CHECK(!Contains(vpuOnly, "cpu.0.mhz"));

    CHECK(hw_mon_list("vpu.", buf, sizeof(buf)) > 0u);
    const std::string dir(buf);
    CHECK(Contains(dir, "vpu.status\tvpu\t\tstr\tr\t1\t1\n"));
    CHECK(Contains(dir, "vpu.opp\tvpu\t\tu64\tr\t1\t1\n"));

    /* 容量截断：不越界、NUL 结尾、返回值 < cap。 */
    char tiny[8];
    const UINTN n = hw_mon_list(nullptr, tiny, sizeof(tiny));
    CHECK(n < sizeof(tiny));
    CHECK(tiny[n] == '\0');
    CHECK(hw_mon_list(nullptr, tiny, 0u) == 0u);
    CHECK(hw_mon_read(nullptr, tiny, 1u) == 0u);
    CHECK(hw_mon_format_kv(tiny, 0u) == 0u);
}

void TestFullTable()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    char path[32];
    for (UINTN i = 0; i < HW_MON_MAX_NODES; ++i) {
        std::snprintf(path, sizeof(path), "n.%u", static_cast<unsigned>(i));
        CHECK(hw_mon_update_u64(path, "g", "", i));
    }
    CHECK(hw_mon_node_count() == HW_MON_MAX_NODES);
    CHECK(!hw_mon_update_u64("n.overflow", "g", "", 1u));

    /* 槽位复用。 */
    CHECK(hw_mon_unregister("n.7"));
    CHECK(hw_mon_node_count() == HW_MON_MAX_NODES - 1u);
    CHECK(hw_mon_update_u64("n.reuse", "g", "", 99u));
    CHECK(hw_mon_node_count() == HW_MON_MAX_NODES);
    UINT64 v = 0u;
    CHECK(hw_mon_read_u64("n.reuse", &v) && v == 99u);
}

/* ------------------------------------------------------------- 掩码/写入 ---- */

/* 只数调用次数的 Pull 节点：掩码关闭时它必须一次都不被调用。 */
UINTN CountingText(VOID *ctx, CHAR8 *buf, UINTN cap)
{
    (VOID)ctx;
    ++gPullCalls;
    if (buf != nullptr && cap > 1u) {
        buf[0] = 'x';
        buf[1] = '\0';
    }
    return 1u;
}

void TestMasks()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    gPullCalls = 0u;

    HwMonNodeDesc d{};
    d.group = "g";
    d.kind = HW_MON_PULL;
    d.read_fn = &CountingText;
    d.path = "g.basic";
    d.level = HW_MON_LVL_BASIC;
    CHECK(hw_mon_register(&d));
    d.path = "g.detail";
    d.level = HW_MON_LVL_DETAIL;
    CHECK(hw_mon_register(&d));
    d.path = "g.debug";
    d.level = HW_MON_LVL_DEBUG;
    CHECK(hw_mon_register(&d));

    /* DETAIL 的 Push 值槽：掩码关闭时 publish 必须是 no-op。 */
    const HwMonHandle pd = RegisterValue("g.pdetail", "g", "", HW_MON_U64, HW_MON_LVL_DETAIL, 0u);
    CHECK(pd != HW_MON_INVALID_HANDLE);

    /* 默认只开 BASIC。 */
    CHECK(hw_mon_get_mask("g") == HW_MON_LVL_BASIC);
    CHECK(hw_mon_enabled("g", HW_MON_LVL_BASIC) != false);
    CHECK(hw_mon_enabled("g", HW_MON_LVL_DETAIL) == false);
    CHECK(hw_mon_enabled("g", HW_MON_LVL_DEBUG) == false);
    CHECK(!hw_mon_handle_enabled(pd));

    char buf[4096];
    CHECK(hw_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.basic"));
    CHECK(!Contains(buf, "g.detail"));
    CHECK(!Contains(buf, "g.debug"));
    CHECK(gPullCalls == 1u); /* 只有 basic 的回调被调用 */

    /* list 仍然列出全部，并带 7 列。 */
    CHECK(hw_mon_list("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.basic\tg\t\tpull\tr\t1\t1\n"));
    CHECK(Contains(buf, "g.detail\tg\t\tpull\tr\t2\t0\n"));
    CHECK(Contains(buf, "g.debug\tg\t\tpull\tr\t4\t0\n"));

    /* 关闭的 DETAIL push：no-op（false），值不变。 */
    CHECK(hw_mon_publish_u64(pd, 7u) == false);
    UINT64 v = 0u;
    CHECK(!hw_mon_read_u64("g.pdetail", &v));
    CHECK(!hw_mon_read_u64_force("g.pdetail", &v));

    /* 打开 DETAIL 立刻生效。 */
    CHECK(hw_mon_set_mask("g", HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL));
    CHECK(hw_mon_enabled("g", HW_MON_LVL_DETAIL) != false);
    CHECK(hw_mon_handle_enabled(pd));
    CHECK(hw_mon_publish_u64(pd, 7u));
    CHECK(hw_mon_read_u64("g.pdetail", &v) && v == 7u);

    gPullCalls = 0u;
    CHECK(hw_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.detail"));
    CHECK(!Contains(buf, "g.debug"));
    CHECK(gPullCalls == 2u); /* basic + detail */

    /* 打开 DEBUG（"all" 路径）。 */
    CHECK(hw_mon_set_mask(nullptr, HW_MON_LVL_ALL));
    CHECK(hw_mon_get_mask(nullptr) == HW_MON_LVL_ALL);
    CHECK(hw_mon_enabled("g", HW_MON_LVL_DEBUG) != false);
    gPullCalls = 0u;
    CHECK(hw_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.debug"));
    CHECK(gPullCalls == 3u);

    /* format_masks 与 per-group 独立。 */
    CHECK(hw_mon_set_mask("other", HW_MON_LVL_DEBUG));
    CHECK(hw_mon_get_mask("other") == HW_MON_LVL_DEBUG);
    CHECK(hw_mon_format_masks(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g=0x7"));
    CHECK(Contains(buf, "other=0x4"));
    CHECK(Contains(buf, "*=0x7"));
    CHECK(hw_mon_get_mask("never-seen") == HW_MON_LVL_ALL); /* 默认掩码已被 all 改过 */

    /* 未登记 group 在默认 BASIC 下返回 BASIC。 */
    hw_mon_registry_reset();
    CHECK(hw_mon_get_mask("never-seen") == HW_MON_LVL_BASIC);
    CHECK(hw_mon_enabled(nullptr, HW_MON_LVL_BASIC) != false);
}

UINT64 gWrittenLevel;

INT32 WriteLevel(VOID *ctx, const CHAR8 *val, UINTN len)
{
    (VOID)ctx;
    if (val == nullptr || len == 0u) return HW_MON_EINVAL;
    UINT64 v = 0u;
    if (!HwMonParseU64(val, &v)) return HW_MON_EINVAL;
    if (v > 2047u) return HW_MON_ERANGE;
    gWrittenLevel = v;
    return HW_MON_OK;
}

void TestWrite()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    gWrittenLevel = 0u;

    /* RW/BASIC 样板。 */
    HwMonNodeDesc d{};
    d.path = "disp.bl.level";
    d.group = "disp";
    d.unit = "";
    d.kind = HW_MON_PULL;
    d.level = HW_MON_LVL_BASIC;
    d.perms = HW_MON_PERM_RW;
    d.write_fn = &WriteLevel;
    CHECK(hw_mon_register(&d));

    char buf[2048];
    CHECK(hw_mon_list("disp.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "disp.bl.level\tdisp\t\tpull\trw\t1\t1\n"));

    CHECK(hw_mon_write("disp.bl.level", "1234", 4u) == HW_MON_OK);
    CHECK(gWrittenLevel == 1234u);
    CHECK(hw_mon_write("disp.bl.level", "9999", 4u) == HW_MON_ERANGE);
    CHECK(hw_mon_write("disp.bl.level", "abcd", 4u) == HW_MON_EINVAL);
    CHECK(hw_mon_write("disp.bl.level", "", 0u) == HW_MON_EINVAL);

    /* 只读节点拒写 → -EACCES。 */
    CHECK(hw_mon_update_u64("ro.node", "disp", "", 1u));
    CHECK(hw_mon_write("ro.node", "1", 1u) == HW_MON_EACCES);

    /* 不存在 → -ENOENT。 */
    CHECK(hw_mon_write("no.such", "1", 1u) == HW_MON_ENOENT);

    /* DETAIL 节点在掩码关闭时写 → -EACCES；打开后可写。 */
    HwMonNodeDesc dd{};
    dd.path = "disp.detail.rw";
    dd.group = "disp";
    dd.kind = HW_MON_PULL;
    dd.level = HW_MON_LVL_DETAIL;
    dd.perms = HW_MON_PERM_RW;
    dd.write_fn = &WriteLevel;
    CHECK(hw_mon_register(&dd));
    CHECK(hw_mon_write("disp.detail.rw", "5", 1u) == HW_MON_EACCES);
    CHECK(hw_mon_set_mask("disp", HW_MON_LVL_ALL));
    CHECK(hw_mon_write("disp.detail.rw", "5", 1u) == HW_MON_OK);
    CHECK(gWrittenLevel == 5u);
}

/* ------------------------------------------------------------------ Klog ---- */

char gRing[256];
HwMonKlogMsgbuf gMb;
UINT32 gRingSize = 256u;

void RingReset(UINT32 size)
{
    std::memset(gRing, 0, sizeof(gRing));
    gRingSize = size;
    gMb.msg_magic = HW_MON_KLOG_MSG_MAGIC;
    gMb.msg_size = static_cast<INT32>(size);
    gMb.msg_bufx = 0;
    gMb.msg_bufr = 0;
    gMb.msg_bufc = gRing;
    (VOID)hw_mon_klog_set_msgbuf(&gMb);
}

void RingAppend(const char *bytes, UINT32 count)
{
    for (UINT32 i = 0; i < count; ++i) {
        gRing[static_cast<UINT32>(gMb.msg_bufx)] = bytes[i];
        gMb.msg_bufx = static_cast<INT32>((static_cast<UINT32>(gMb.msg_bufx) + 1u) % gRingSize);
    }
}

/* 追加一段可校验序列：绝对偏移 k 的字节 = 'a' + k % 26。 */
void RingAppendSeq(UINT32 count, UINT32 base)
{
    for (UINT32 i = 0; i < count; ++i) {
        const char c = static_cast<char>('a' + ((base + i) % 26u));
        RingAppend(&c, 1u);
    }
}

void TestKlog()
{
    RingReset(256u);
    HwMonKlogReader r1;
    HwMonKlogReader r2;
    hw_mon_klog_reader_init(&r1);
    hw_mon_klog_reader_init(&r2);

    char out[1024];
    UINT64 next = 0u;
    UINT64 lost = 0u;
    UINTN len = 0u;

    RingAppendSeq(100u, 0u);
    CHECK(hw_mon_klog_read(&r1, 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 100u);
    CHECK(next == 100u);
    CHECK(lost == 0u);
    CHECK(out[0] == 'a');

    /* 第二个 reader 的游标完全独立：同样能从 0 读到同样 100 字节。 */
    UINT64 next2 = 0u;
    UINTN len2 = 0u;
    UINT64 lost2 = 0u;
    CHECK(hw_mon_klog_read(&r2, 0u, out, sizeof(out), &next2, &lost2, &len2) == HW_MON_OK);
    CHECK(len2 == 100u && next2 == 100u);

    /* 增量：r1 只读新增的 10 字节。 */
    RingAppendSeq(10u, 100u);
    CHECK(hw_mon_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 10u);
    CHECK(out[0] == static_cast<char>('a' + (100u % 26u)));
    CHECK(next == 110u);

    /* 回绕：再写 200 字节，r1 从 110 读到 310（跨过环尾）。 */
    RingAppendSeq(200u, 110u);
    CHECK(hw_mon_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 200u);
    CHECK(out[0] == static_cast<char>('a' + (110u % 26u)));
    CHECK(out[199] == static_cast<char>('a' + (309u % 26u)));
    CHECK(next == 310u);

    /* 继续按段推进 head（每段 <= 环长，这样"总写入字节数"的增量重建是准确的）。 */
    RingAppendSeq(200u, 310u);
    CHECK(hw_mon_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 200u && next == 510u);
    RingAppendSeq(150u, 510u);
    CHECK(hw_mon_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 150u && next == 660u);

    /* 落后一整圈：游标远小于 head，报 lost 并只交出环里现存的最新 256 字节。 */
    CHECK(hw_mon_klog_read(&r1, 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 256u);
    CHECK(lost == 404u); /* 660 - 256 */
    CHECK(out[0] == static_cast<char>('a' + (404u % 26u)));
    CHECK(next == 660u);

    /* seek-only：dst == nullptr 只回报 head。 */
    RingAppendSeq(5u, 660u);
    UINT64 seek = 0u;
    CHECK(hw_mon_klog_read(&r1, 0u, nullptr, 0u, &seek, &lost, &len) == HW_MON_OK);
    CHECK(seek == 665u);
    CHECK(len == 0u);

    /* tail：读最后 4 字节。 */
    CHECK(hw_mon_klog_read(&r1, HW_MON_LOG_CURSOR_TAIL, out, 4u, &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 4u);
    CHECK(out[0] == static_cast<char>('a' + (661u % 26u)));
    CHECK(out[3] == static_cast<char>('a' + (664u % 26u)));
    CHECK(next == 665u);

    /* head 查询接口 */
    UINT64 head = 0u;
    CHECK(hw_mon_klog_head(&r1, &head) == HW_MON_OK);
    CHECK(head == 665u);

    /* NUL 空洞：首读跳过，但游标要跨过它（否则下一读会重放）。 */
    RingReset(256u);
    char zeros[50];
    std::memset(zeros, 0, sizeof(zeros));
    RingAppend(zeros, 50u);
    char qs[20];
    for (UINTN i = 0; i < sizeof(qs); ++i) qs[i] = 'q';
    RingAppend(qs, 20u);

    HwMonKlogReader r3;
    hw_mon_klog_reader_init(&r3);
    CHECK(hw_mon_klog_read(&r3, 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 20u);
    CHECK(out[0] == 'q');
    CHECK(next == 70u);
    CHECK(hw_mon_klog_read(&r3, next, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 0u);

    /* 退役的环（magic 不对）报 ENODEV，而不是交垃圾数据。 */
    gMb.msg_magic = 0;
    CHECK(hw_mon_klog_read(&r3, 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_ENODEV);
    gMb.msg_magic = HW_MON_KLOG_MSG_MAGIC;
}

/* --------------------------------------------------------------- 日志中心 --- */

INT32 FakeLogRead(VOID *ctx, UINT64 cursor, CHAR8 *dst, UINTN cap, UINT64 *out_next,
                  UINT64 *out_lost, UINTN *out_len)
{
    (VOID)ctx;
    const char *text = "fake-line\n";
    UINTN n = 0;
    while (text[n] != '\0' && n < cap) {
        dst[n] = text[n];
        ++n;
    }
    if (out_next != nullptr) *out_next = cursor + n;
    if (out_lost != nullptr) *out_lost = 0u;
    if (out_len != nullptr) *out_len = n;
    return HW_MON_OK;
}

void TestLogHub()
{
    hw_mon_log_hub_reset();
    char buf[512];
    CHECK(hw_mon_log_list(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "klog\n"));

    HwMonLogSourceDesc desc{};
    desc.name = "fake";
    desc.read_fn = &FakeLogRead;
    CHECK(hw_mon_log_register(&desc));
    CHECK(!hw_mon_log_register(nullptr));

    char out[64];
    UINT64 next = 0u;
    UINT64 lost = 0u;
    UINTN len = 0u;
    CHECK(hw_mon_log_read("fake", 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_OK);
    CHECK(len == 10u);
    CHECK(next == 10u);
    CHECK_TEXT(std::string(out, len), "fake-line\n");

    CHECK(hw_mon_log_read("nosuch", 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_ENOENT);

    /* 满槽：klog + 15 个 = 16，第 17 个失败。 */
    HwMonLogSourceDesc extra{};
    extra.read_fn = &FakeLogRead;
    char name[16];
    int added = 0;
    for (int i = 0; i < 20; ++i) {
        std::snprintf(name, sizeof(name), "s%d", i);
        extra.name = name;
        if (hw_mon_log_register(&extra)) ++added;
    }
    CHECK(added == static_cast<int>(HW_MON_MAX_LOG_SOURCES) - 2); /* klog + fake 已占 2 */

    CHECK(hw_mon_log_unregister("fake"));
    CHECK(!hw_mon_log_unregister("fake"));
    CHECK(hw_mon_log_read("fake", 0u, out, sizeof(out), &next, &lost, &len) == HW_MON_ENOENT);
}

/* ---------------------------------------------------------------- 控制台 ---- */

void TestConsole()
{
    hw_mon_registry_reset();
    hw_mon_log_hub_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    RingReset(256u);
    RingAppendSeq(32u, 0u);
    CHECK(hw_mon_update_u64("vpu.opp", "vpu", "", 1u));
    CHECK(hw_mon_update_u64("cpu.0.mhz", "cpu", "MHz", 1517u));

    std::string out;
    CHECK(!hw_mon_handle_command("hud.on", &CaptureOut, &out)); /* 别的家族不认领 */
    CHECK(!hw_mon_handle_command("stats", &CaptureOut, &out));
    CHECK(!hw_mon_handle_command("mon.list", &CaptureOut, &out)); /* 旧前缀不再认领 */
    out.clear();
    CHECK(hw_mon_handle_command("hwmon", &CaptureOut, &out)); /* 裸 hwmon = help */
    CHECK(Contains(out, "hwmon.list"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.list vpu.", &CaptureOut, &out));
    CHECK(Contains(out, "vpu.opp\tvpu\t\tu64\tr\t1\t1"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.read", &CaptureOut, &out));
    CHECK(Contains(out, "cpu.0.mhz\tcpu\tMHz\t1517"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.logs", &CaptureOut, &out));
    CHECK(Contains(out, "klog"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.log klog tail 8", &CaptureOut, &out));
    CHECK(Contains(out, "next=32"));
    CHECK(Contains(out, "len=8"));
    CHECK(Contains(out, "source=klog"));
    CHECK(Contains(out, "yzabcdef")); /* 尾部 8 字节 = 偏移 24..31 */

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.log klog 0 4", &CaptureOut, &out));
    CHECK(Contains(out, "abcd"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.log nosuch", &CaptureOut, &out));
    CHECK(Contains(out, "no such log source"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.log klog bogus 8", &CaptureOut, &out));
    CHECK(Contains(out, "bad args"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.help", &CaptureOut, &out));
    CHECK(Contains(out, "hwmon.list"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.mask", &CaptureOut, &out));
    CHECK(Contains(out, "vpu=0x1"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.mask vpu 0x3", &CaptureOut, &out));
    CHECK(Contains(out, "mask vpu=0x3"));
    CHECK(hw_mon_get_mask("vpu") == (HW_MON_LVL_BASIC | HW_MON_LVL_DETAIL));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.mask vpu", &CaptureOut, &out));
    CHECK(Contains(out, "vpu=0x3"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.mask all 0x1", &CaptureOut, &out));
    CHECK(Contains(out, "mask all=0x1"));

    /* hwmon.write：只读节点报 -EACCES，RW 节点生效。 */
    out.clear();
    CHECK(hw_mon_handle_command("hwmon.write vpu.opp 1", &CaptureOut, &out));
    CHECK(Contains(out, "failed rc=-13"));

    HwMonNodeDesc rw{};
    rw.path = "hud.enable";
    rw.group = "hud";
    rw.kind = HW_MON_PULL;
    rw.level = HW_MON_LVL_BASIC;
    rw.perms = HW_MON_PERM_RW;
    rw.write_fn = &WriteLevel;
    CHECK(hw_mon_register(&rw));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.write hud.enable 1234", &CaptureOut, &out));
    CHECK(Contains(out, "write hud.enable ok"));

    out.clear();
    CHECK(hw_mon_handle_command("hwmon.what", &CaptureOut, &out));
    CHECK(Contains(out, "unknown command"));
}

/* ------------------------------------------------------------------- HUD ---- */

UINT64 gUptimeMs;
UINT64 gVsyncCount;
UINT64 gGpuBusyTicks;

BOOL ReadUptimeCb(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = gUptimeMs;
    return true;
}

BOOL ReadVsyncCb(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = gVsyncCount;
    return true;
}

BOOL ReadGpuBusyCb(VOID *ctx, UINT64 *out)
{
    (VOID)ctx;
    *out = gGpuBusyTicks;
    return true;
}

void RegisterPullU64Level(const char *path, const char *group, const char *unit, UINT32 level,
                          HwMonReadU64Fn fn)
{
    HwMonNodeDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = HW_MON_PULL;
    desc.level = level;
    desc.read_u64_fn = fn;
    CHECK(hw_mon_register(&desc));
}

void TestHud()
{
    hw_mon_registry_reset();
    hw_mon_set_clock_for_test(&TestClockUs);
    /* 先把掩码全开把节点（含 DETAIL/DEBUG 的 Push 初值）注册进去；随后回到默认 BASIC
     * 验证"关闭态不采样"。 */
    CHECK(hw_mon_set_mask(nullptr, HW_MON_LVL_ALL));

    /* BASIC：任何掩码下都读得到，HUD 的两行主要靠它们。 */
    RegisterPullU64Level("sys.uptime_ms", "sys", "ms", HW_MON_LVL_BASIC, &ReadUptimeCb);
    CHECK(hw_mon_update_u64("gpu.active", "gpu", "", 1u));
    CHECK(hw_mon_update_u64("gpu.freq_mhz", "gpu", "MHz", 670u));
    CHECK(hw_mon_update_u64("cpu.0.freq_mhz", "cpu", "MHz", 1517u));
    CHECK(hw_mon_update_u64("cpu.4.freq_mhz", "cpu", "MHz", 710u));
    CHECK(hw_mon_update_u64("cpu.7.freq_mhz", "cpu", "MHz", 845u));
    CHECK(hw_mon_update_u64("mem.free_kb", "mem", "KB", 359424u));
    CHECK(hw_mon_update_u64("mem.wired_kb", "mem", "KB", 122880u));
    CHECK(hw_mon_update_u64("disp.bl.level", "disp", "", 2047u));

    /* DETAIL / DEBUG：默认关闭，HUD 应优雅显示 "--" 而不是撒谎的 0。 */
    RegisterPullU64Level("disp.panel.vsync", "disp", "", HW_MON_LVL_DETAIL, &ReadVsyncCb);
    RegisterPullU64Level("gpu.busy_ticks", "gpu", "tick", HW_MON_LVL_DEBUG, &ReadGpuBusyCb);
    /* DETAIL/DEBUG 的 Push 值槽必须按自己的级别注册：update_* 的自动注册是 BASIC。 */
    {
        HwMonValueDesc push{};
        push.group = "disp";
        push.kind = HW_MON_U64;
        push.level = HW_MON_LVL_DETAIL;
        push.path = "disp.bl.max";
        push.unit = "";
        const HwMonHandle blMax = hw_mon_register_value(&push);
        CHECK(blMax != HW_MON_INVALID_HANDLE);
        CHECK(hw_mon_publish_u64(blMax, 2047u));

        push.path = "disp.panel.copy_us_last";
        push.unit = "us";
        push.level = HW_MON_LVL_DEBUG;
        const HwMonHandle copyUs = hw_mon_register_value(&push);
        CHECK(copyUs != HW_MON_INVALID_HANDLE);
        CHECK(hw_mon_publish_u64(copyUs, 8000u));
    }

    /* 回到默认：只有 BASIC 生效。 */
    CHECK(hw_mon_set_mask(nullptr, HW_MON_LVL_BASIC));

    constexpr UINT32 kW = 1000u;
    constexpr UINT32 kH = 300u;
    constexpr UINT32 kStride = kW * 4u;
    std::vector<UINT8> fb(static_cast<size_t>(kStride) * kH, 0u);

    dagu_hud_init(); /* 同时注册 hud.enable（RW/BASIC） */

    /* ---- hud.enable：RW 样板 ---- */
    UINT64 enabled = 99u;
    CHECK(hw_mon_read_u64("hud.enable", &enabled));
    CHECK(enabled == 0u);
    CHECK(hw_mon_write("hud.enable", "1", 1u) == HW_MON_OK);
    CHECK(dagu_hud_is_enabled() == 1u);
    CHECK(hw_mon_write("hud.enable", "0", 1u) == HW_MON_OK);
    CHECK(dagu_hud_is_enabled() == 0u);
    CHECK(hw_mon_write("hud.enable", "x", 1u) == HW_MON_EINVAL);
    CHECK(hw_mon_write("hud.enable", "11", 2u) == HW_MON_EINVAL);

    dagu_hud_set_enabled(1u);
    dagu_hud_reset_metrics();
    dagu_hud_register_fb(fb.data(), kW, kH, kStride, static_cast<UINT64>(fb.size()));

    /* ---- 关闭态：DETAIL/DEBUG 节点不参与，画面仍然画出来 ---- */
    gUptimeMs = 1000u;
    gVsyncCount = 0u;
    gGpuBusyTicks = 0u;
    dagu_hud_on_frame(fb.data(), kW, kH, kStride, static_cast<UINT64>(fb.size()));
    gUptimeMs = 2000u;
    gVsyncCount = 60u;
    gGpuBusyTicks = 19200000ULL;
    dagu_hud_on_frame(fb.data(), kW, kH, kStride, static_cast<UINT64>(fb.size()));
    {
        UINT32 fps10 = 1u, copyMs10 = 1u, gpuPct = 0u, freeMb = 0u, blPct = 0u;
        dagu_hud_get_last_metrics(&fps10, &copyMs10, &gpuPct, &freeMb, &blPct);
        CHECK(fps10 == 0u);    /* 没有 vsync 读数：不猜 */
        CHECK(copyMs10 == 0u); /* 没有 copy_us 读数 */
        CHECK(freeMb == 351u); /* BASIC 节点照常 */
        CHECK(blPct == 100u);  /* bl.max 关闭时用面板固定上限 2047 */
    }
    {
        bool painted = false;
        for (size_t i = 0; i < fb.size(); ++i) {
            if (fb[i] != 0u) {
                painted = true;
                break;
            }
        }
        CHECK(painted);
    }

    /* ---- 打开 DETAIL+DEBUG：立刻生效（回调被调用、指标变真实） ---- */
    CHECK(hw_mon_set_mask(nullptr, HW_MON_LVL_ALL));

    dagu_hud_reset_metrics();
    gUptimeMs = 3000u;
    gVsyncCount = 0u;
    gGpuBusyTicks = 0u;
    dagu_hud_on_frame(fb.data(), kW, kH, kStride, static_cast<UINT64>(fb.size()));
    gUptimeMs = 4000u;
    gVsyncCount = 60u;
    gGpuBusyTicks = 19200000ULL;
    dagu_hud_on_frame(fb.data(), kW, kH, kStride, static_cast<UINT64>(fb.size()));

    UINT32 fps10 = 0u;
    UINT32 copyMs10 = 0u;
    UINT32 gpuPct = 0u;
    UINT32 freeMb = 0u;
    UINT32 blPct = 0u;
    dagu_hud_get_last_metrics(&fps10, &copyMs10, &gpuPct, &freeMb, &blPct);
    CHECK(fps10 == 600u);   /* 60.0 fps */
    CHECK(copyMs10 == 80u); /* 8000 us = 8.0 ms */
    CHECK(gpuPct == 100u);
    CHECK(freeMb == 351u);
    CHECK(blPct == 100u);

    /* 画到 (28,76) 那块，且没有越界写。 */
    bool painted = false;
    for (size_t i = 0; i < fb.size(); ++i) {
        if (fb[i] != 0u) {
            painted = true;
            break;
        }
    }
    CHECK(painted);
    CHECK(fb[0] == 0u);
    CHECK(fb[static_cast<size_t>(kStride) * (kH - 1u) + kStride - 1u] == 0u);

    /* 位置切换后仍能画（hud.pos br）。 */
    std::string out;
    CHECK(dagu_hud_handle_command("hud.pos br", &CaptureOut, &out));
    CHECK(dagu_hud_get_pos() == static_cast<UINT32>(DAGU_HUD_POS_BR));
    CHECK(Contains(out, "pos=br"));

    out.clear();
    CHECK(dagu_hud_handle_command("hud.status", &CaptureOut, &out));
    CHECK(Contains(out, "fps=60.0"));
    CHECK(Contains(out, "free=351M"));

    out.clear();
    CHECK(!dagu_hud_handle_command("hwmon.read", &CaptureOut, &out));
    CHECK(dagu_hud_handle_command("hud.help", &CaptureOut, &out));
    CHECK(Contains(out, "hud.on"));

    CHECK(dagu_hud_handle_command("hud.off", &CaptureOut, &out));
    CHECK(dagu_hud_is_enabled() == 0u);
}

} /* namespace */

int main()
{
    TestValues();
    TestHandleGeneration();
    TestFreshness();
    TestPull();
    TestTsvAndPrefix();
    TestFullTable();
    TestMasks();
    TestWrite();
    TestKlog();
    TestLogHub();
    TestConsole();
    TestHud();

    if (gFails != 0) {
        std::fprintf(stderr, "test_hwmonitor: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("test_hwmonitor: ok (12 groups)\n");
    return 0;
}
