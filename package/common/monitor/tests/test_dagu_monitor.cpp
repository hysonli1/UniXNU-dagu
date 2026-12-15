/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/common/monitor/tests/test_dagu_monitor.cpp —— DaguMonitor v2 宿主单测。
 *
 * 覆盖（对应交付契约）：
 *   - 节点：注册/同 path 幂等覆盖/移除/槽位复用/满槽错误、u64/i64/str/pull 读写
 *   - TSV：值转义、前缀过滤、目录 kind 列、容量截断
 *   - KlogRing：两个 reader 独立游标、回绕、落后丢字节、NUL 空洞跳过、seek-only、tail
 *   - DaguLogHub：内建 klog、可插拔源注册/移除/满槽、读取
 *   - mon.* 控制台：mon.list/mon.read/mon.logs/mon.log 的应答与错误
 *   - DaguHud：完全通过注册中心取数，指标与像素都能验证（原 hud_host_test 升级版）
 *
 * 由 tests/run-host-tests.sh 编译（-DDAGU_MONITOR_HOST_TEST、C++20、-Werror、0 静态构造器）。
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "monitor/DaguMonitor.h"
#include "monitor/core/DaguLogHub.h"
#include "monitor/core/DaguMonText.h"
#include "monitor/core/DaguNodeRegistry.h"
#include "monitor/core/KlogRing.h"
#include "monitor/hud/DaguHud.h"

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

/* ------------------------------------------------------------------ 节点 ------ */

UINT64 gPullCalls;
char gTextValue[64] = "hello-pull\r\n";

UINTN PullText(VOID *ctx, CHAR8 *buf, UINTN cap)
{
    (VOID)ctx;
    ++gPullCalls;
    /* 回调内部再调用注册中心：只有"回调在锁外执行"才可能不自己等死。 */
    (VOID)dagu_mon_update_u64("pull.seen", "grp", "", gPullCalls);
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
    const char *text = "77";
    UINTN n = 0;
    while (text[n] != '\0' && n + 1u < cap) {
        buf[n] = text[n];
        ++n;
    }
    return n;
}

void TestNodes()
{
    dagu_mon_registry_reset();
    CHECK(dagu_mon_node_count() == 0u);

    CHECK(dagu_mon_update_u64("a.b", "grp", "u", 42u));
    UINT64 v = 0;
    CHECK(dagu_mon_read_u64("a.b", &v));
    CHECK(v == 42u);

    /* 同 path 幂等覆盖：不重复占槽。 */
    CHECK(dagu_mon_update_u64("a.b", "grp", "u", 43u));
    CHECK(dagu_mon_node_count() == 1u);
    CHECK(dagu_mon_read_u64("a.b", &v) && v == 43u);

    CHECK(dagu_mon_update_i64("a.i", "grp", "ms", -7));
    char buf[4096];
    CHECK(dagu_mon_read("a.i", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(buf, "a.i\tgrp\tms\t-7\n");

    CHECK(dagu_mon_update_str("a.s", "grp", "", "hello"));
    CHECK(dagu_mon_read("a.s", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(buf, "a.s\tgrp\t\thello\n");

    /* 目录 / KV / 计数 */
    CHECK(dagu_mon_list(nullptr, buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "a.s\tgrp\t\tstr\tr\t1\t1\n"));
    CHECK(Contains(buf, "a.i\tgrp\tms\ti64\tr\t1\t1\n"));
    CHECK(dagu_mon_format_kv(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "STATS v=2"));
    CHECK(Contains(buf, "a.b=43"));

    CHECK(dagu_mon_unregister("a.s"));
    CHECK(!dagu_mon_unregister("a.s"));
    CHECK(!dagu_mon_read_u64("a.s", &v));
    CHECK(dagu_mon_node_count() == 2u);

    /* 非法入参 */
    CHECK(!dagu_mon_register(nullptr));
    DaguMonNodeDesc bad{};
    bad.path = "no.cb";
    bad.kind = DAGU_MON_PULL;
    CHECK(!dagu_mon_register(&bad));
    char longPath[DAGU_MON_MAX_PATH + 8];
    for (UINTN i = 0; i < sizeof(longPath) - 1u; ++i) longPath[i] = 'x';
    longPath[sizeof(longPath) - 1u] = '\0';
    CHECK(!dagu_mon_update_u64(longPath, "g", "", 1u));
}

void TestPull()
{
    dagu_mon_registry_reset();
    gPullCalls = 0u;

    DaguMonNodeDesc desc{};
    desc.path = "pull.text";
    desc.group = "pull";
    desc.unit = "";
    desc.kind = DAGU_MON_PULL;
    desc.read_fn = &PullText;
    CHECK(dagu_mon_register(&desc));

    char buf[512];
    CHECK(dagu_mon_read("pull.text", buf, sizeof(buf)) > 0u);
    /* Pull 节点的文本带引号并转义，保证 TSV 仍是行内一格。 */
    CHECK(Contains(buf, "\"hello-pull\""));
    CHECK(gPullCalls == 1u);
    UINT64 seen = 0u;
    CHECK(dagu_mon_read_u64("pull.seen", &seen) && seen == 1u);

    /* 只给 read_u64_fn：数值读零格式化，且 dagu_mon_read() 必须输出十进制数值（非 "-"）。 */
    DaguMonNodeDesc num{};
    num.path = "pull.num";
    num.group = "pull";
    num.unit = "MHz";
    num.kind = DAGU_MON_PULL;
    num.read_u64_fn = &PullU64;
    CHECK(dagu_mon_register(&num));
    UINT64 v = 0u;
    CHECK(dagu_mon_read_u64("pull.num", &v) && v == 1234u);
    CHECK(dagu_mon_read("pull.num", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(std::string(buf), "pull.num\tpull\tMHz\t1234\n");

    /* read_u64_fn 返回 false 时，dagu_mon_read() 退回 "-"。 */
    DaguMonNodeDesc numFail{};
    numFail.path = "pull.fail";
    numFail.group = "pull";
    numFail.kind = DAGU_MON_PULL;
    numFail.read_u64_fn = [](VOID *, UINT64 *) -> BOOL { return false; };
    CHECK(dagu_mon_register(&numFail));
    CHECK(dagu_mon_read("pull.fail", buf, sizeof(buf)) > 0u);
    CHECK_TEXT(std::string(buf), "pull.fail\tpull\t\t-\n");

    /* 只给 read_fn 的数值节点：read_u64 退回解析文本。 */
    DaguMonNodeDesc textOnly{};
    textOnly.path = "pull.onlytext";
    textOnly.kind = DAGU_MON_PULL;
    textOnly.read_fn = &PullNumberText;
    CHECK(dagu_mon_register(&textOnly));
    CHECK(dagu_mon_read_u64("pull.onlytext", &v) && v == 77u);

    /* 覆写同一个 Pull 节点的回调（幂等更新，不新增槽）。 */
    const UINTN before = dagu_mon_node_count();
    CHECK(dagu_mon_register(&desc));
    CHECK(dagu_mon_node_count() == before);

    /* 移除后回调不再被调用。 */
    CHECK(dagu_mon_unregister("pull.text"));
    CHECK(!dagu_mon_read_u64("pull.text", &v));
    const UINT64 callsAtRemove = gPullCalls;
    CHECK_TEXT(std::string(dagu_mon_read("pull.text", buf, sizeof(buf)) ? buf : ""), "");
    CHECK(gPullCalls == callsAtRemove);
}

void TestTsvAndPrefix()
{
    dagu_mon_registry_reset();
    CHECK(dagu_mon_update_str("vpu.status", "vpu", "", "a\tb\nc\rd\\e"));
    CHECK(dagu_mon_update_u64("vpu.opp", "vpu", "", 2u));
    CHECK(dagu_mon_update_u64("cpu.0.mhz", "cpu", "MHz", 1517u));

    char buf[4096];
    CHECK(dagu_mon_read(nullptr, buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "vpu.status\tvpu\t\ta\\tb\\nc\\rd\\\\e\n"));
    CHECK(Contains(buf, "vpu.opp\tvpu\t\t2\n"));

    CHECK(dagu_mon_read("vpu.", buf, sizeof(buf)) > 0u);
    const std::string vpuOnly(buf);
    CHECK(Contains(vpuOnly, "vpu.opp"));
    CHECK(!Contains(vpuOnly, "cpu.0.mhz"));

    CHECK(dagu_mon_list("vpu.", buf, sizeof(buf)) > 0u);
    const std::string dir(buf);
    CHECK(Contains(dir, "vpu.status\tvpu\t\tstr\tr\t1\t1\n"));
    CHECK(Contains(dir, "vpu.opp\tvpu\t\tu64\tr\t1\t1\n"));

    /* 容量截断：不越界、NUL 结尾、返回值 < cap。 */
    char tiny[8];
    const UINTN n = dagu_mon_list(nullptr, tiny, sizeof(tiny));
    CHECK(n < sizeof(tiny));
    CHECK(tiny[n] == '\0');
    CHECK(dagu_mon_list(nullptr, tiny, 0u) == 0u);
    CHECK(dagu_mon_read(nullptr, tiny, 1u) == 0u);
}

void TestFullTable()
{
    dagu_mon_registry_reset();
    char path[32];
    for (UINTN i = 0; i < DAGU_MON_MAX_NODES; ++i) {
        std::snprintf(path, sizeof(path), "n.%u", static_cast<unsigned>(i));
        CHECK(dagu_mon_update_u64(path, "g", "", i));
    }
    CHECK(dagu_mon_node_count() == DAGU_MON_MAX_NODES);
    CHECK(!dagu_mon_update_u64("n.overflow", "g", "", 1u));

    /* 槽位复用。 */
    CHECK(dagu_mon_unregister("n.7"));
    CHECK(dagu_mon_node_count() == DAGU_MON_MAX_NODES - 1u);
    CHECK(dagu_mon_update_u64("n.reuse", "g", "", 99u));
    CHECK(dagu_mon_node_count() == DAGU_MON_MAX_NODES);
    UINT64 v = 0u;
    CHECK(dagu_mon_read_u64("n.reuse", &v) && v == 99u);
}

/* --------------------------------------------------------------- 掩码/写入 ---- */

/* 只数调用次数的 Pull 节点：掩码关闭时它必须一次都不被调用。 */
UINTN CountingText(VOID *ctx, CHAR8 *buf, UINTN cap)
{
    (VOID)ctx;
    ++gPullCalls;
    const char *text = "x";
    if (buf != nullptr && cap > 1u) {
        buf[0] = text[0];
        buf[1] = '\0';
    }
    return 1u;
}

void TestMasks()
{
    dagu_mon_registry_reset();
    gPullCalls = 0u;

    DaguMonNodeDesc d{};
    d.group = "g";
    d.kind = DAGU_MON_PULL;
    d.read_fn = &CountingText;
    d.path = "g.basic";
    d.level = DAGU_MON_LVL_BASIC;
    CHECK(dagu_mon_register(&d));
    d.path = "g.detail";
    d.level = DAGU_MON_LVL_DETAIL;
    CHECK(dagu_mon_register(&d));
    d.path = "g.debug";
    d.level = DAGU_MON_LVL_DEBUG;
    CHECK(dagu_mon_register(&d));

    /* DETAIL 的 Push 节点：掩码关闭时 update 必须是 no-op。 */
    DaguMonNodeDesc pd{};
    pd.path = "g.pdetail";
    pd.group = "g";
    pd.kind = DAGU_MON_U64;
    pd.level = DAGU_MON_LVL_DETAIL;
    CHECK(dagu_mon_register(&pd));

    /* 默认只开 BASIC。 */
    CHECK(dagu_mon_get_mask("g") == DAGU_MON_LVL_BASIC);
    CHECK(dagu_mon_enabled("g", DAGU_MON_LVL_BASIC) != false);
    CHECK(dagu_mon_enabled("g", DAGU_MON_LVL_DETAIL) == false);
    CHECK(dagu_mon_enabled("g", DAGU_MON_LVL_DEBUG) == false);

    char buf[4096];
    CHECK(dagu_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.basic"));
    CHECK(!Contains(buf, "g.detail"));
    CHECK(!Contains(buf, "g.debug"));
    CHECK(gPullCalls == 1u); /* 只有 basic 的回调被调用 */

    /* list 仍然列出全部，并带 7 列。 */
    CHECK(dagu_mon_list("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.basic\tg\t\tpull\tr\t1\t1\n"));
    CHECK(Contains(buf, "g.detail\tg\t\tpull\tr\t2\t0\n"));
    CHECK(Contains(buf, "g.debug\tg\t\tpull\tr\t4\t0\n"));

    /* 关闭的 DETAIL Push：no-op（false），值不变。 */
    CHECK(dagu_mon_update_u64("g.pdetail", "g", "", 7u) == false);
    UINT64 v = 0u;
    CHECK(!dagu_mon_read_u64("g.pdetail", &v));

    /* 打开 DETAIL 立刻生效。 */
    CHECK(dagu_mon_set_mask("g", DAGU_MON_LVL_BASIC | DAGU_MON_LVL_DETAIL));
    CHECK(dagu_mon_enabled("g", DAGU_MON_LVL_DETAIL) != false);
    CHECK(dagu_mon_update_u64("g.pdetail", "g", "", 7u));
    CHECK(dagu_mon_read_u64("g.pdetail", &v) && v == 7u);

    gPullCalls = 0u;
    CHECK(dagu_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.detail"));
    CHECK(!Contains(buf, "g.debug"));
    CHECK(gPullCalls == 2u); /* basic + detail */

    /* 打开 DEBUG（"all" 路径）。 */
    CHECK(dagu_mon_set_mask(nullptr, DAGU_MON_LVL_ALL));
    CHECK(dagu_mon_get_mask(nullptr) == DAGU_MON_LVL_ALL);
    CHECK(dagu_mon_enabled("g", DAGU_MON_LVL_DEBUG) != false);
    gPullCalls = 0u;
    CHECK(dagu_mon_read("g.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g.debug"));
    CHECK(gPullCalls == 3u);

    /* format_masks 与 per-group 独立。 */
    CHECK(dagu_mon_set_mask("other", DAGU_MON_LVL_DEBUG));
    CHECK(dagu_mon_get_mask("other") == DAGU_MON_LVL_DEBUG);
    CHECK(dagu_mon_format_masks(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "g=0x7"));
    CHECK(Contains(buf, "other=0x4"));
    CHECK(Contains(buf, "*=0x7"));
    CHECK(dagu_mon_get_mask("never-seen") == DAGU_MON_LVL_ALL); /* 默认掩码已被 all 改过 */

    /* 未登记 group 在默认 BASIC 下返回 BASIC。 */
    dagu_mon_registry_reset();
    CHECK(dagu_mon_get_mask("never-seen") == DAGU_MON_LVL_BASIC);
}

UINT64 gWrittenLevel;

INT32 WriteLevel(VOID *ctx, const CHAR8 *val, UINTN len)
{
    (VOID)ctx;
    if (val == nullptr || len == 0u) return DAGU_MON_EINVAL;
    UINT64 v = 0u;
    if (!DaguMonParseU64(val, &v)) return DAGU_MON_EINVAL;
    if (v > 2047u) return DAGU_MON_ERANGE;
    gWrittenLevel = v;
    return DAGU_MON_OK;
}

void TestWrite()
{
    dagu_mon_registry_reset();
    gWrittenLevel = 0u;

    /* disp.bl.level：RW/BASIC 样板。 */
    DaguMonNodeDesc d{};
    d.path = "disp.bl.level";
    d.group = "disp";
    d.unit = "";
    d.kind = DAGU_MON_PULL;
    d.level = DAGU_MON_LVL_BASIC;
    d.perms = DAGU_MON_PERM_RW;
    d.read_u64_fn = nullptr;
    d.read_fn = nullptr;
    d.write_fn = &WriteLevel;
    CHECK(dagu_mon_register(&d));

    char buf[2048];
    CHECK(dagu_mon_list("disp.", buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "disp.bl.level\tdisp\t\tpull\trw\t1\t1\n"));

    CHECK(dagu_mon_write("disp.bl.level", "1234", 4u) == DAGU_MON_OK);
    CHECK(gWrittenLevel == 1234u);
    CHECK(dagu_mon_write("disp.bl.level", "9999", 4u) == DAGU_MON_ERANGE);
    CHECK(dagu_mon_write("disp.bl.level", "abcd", 4u) == DAGU_MON_EINVAL);
    CHECK(dagu_mon_write("disp.bl.level", "", 0u) == DAGU_MON_EINVAL);

    /* 只读节点拒写 → -EACCES。 */
    CHECK(dagu_mon_update_u64("ro.node", "disp", "", 1u));
    CHECK(dagu_mon_write("ro.node", "1", 1u) == DAGU_MON_EACCES);

    /* 不存在 → -ENOENT。 */
    CHECK(dagu_mon_write("no.such", "1", 1u) == DAGU_MON_ENOENT);

    /* DETAIL 节点在掩码关闭时写 → -EACCES；打开后可写。 */
    DaguMonNodeDesc dd{};
    dd.path = "disp.detail.rw";
    dd.group = "disp";
    dd.kind = DAGU_MON_PULL;
    dd.level = DAGU_MON_LVL_DETAIL;
    dd.perms = DAGU_MON_PERM_RW;
    dd.write_fn = &WriteLevel;
    CHECK(dagu_mon_register(&dd));
    CHECK(dagu_mon_write("disp.detail.rw", "5", 1u) == DAGU_MON_EACCES);
    CHECK(dagu_mon_set_mask("disp", DAGU_MON_LVL_ALL));
    CHECK(dagu_mon_write("disp.detail.rw", "5", 1u) == DAGU_MON_OK);
    CHECK(gWrittenLevel == 5u);
}

/* ------------------------------------------------------------------ Klog ------ */

char gRing[256];
DaguKlogMsgbuf gMb;
UINT32 gRingSize = 256u;

void RingReset(UINT32 size)
{
    std::memset(gRing, 0, sizeof(gRing));
    gRingSize = size;
    gMb.msg_magic = DAGU_KLOG_MSG_MAGIC;
    gMb.msg_size = static_cast<INT32>(size);
    gMb.msg_bufx = 0;
    gMb.msg_bufr = 0;
    gMb.msg_bufc = gRing;
    (VOID)dagu_klog_set_msgbuf(&gMb);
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
    DaguKlogReader r1;
    DaguKlogReader r2;
    dagu_klog_reader_init(&r1);
    dagu_klog_reader_init(&r2);

    char out[1024];
    UINT64 next = 0u;
    UINT64 lost = 0u;
    UINTN len = 0u;

    RingAppendSeq(100u, 0u);
    CHECK(dagu_klog_read(&r1, 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 100u);
    CHECK(next == 100u);
    CHECK(lost == 0u);
    CHECK(out[0] == 'a');

    /* 第二个 reader 的游标完全独立：同样能从 0 读到同样 100 字节。 */
    UINT64 next2 = 0u;
    UINTN len2 = 0u;
    UINT64 lost2 = 0u;
    CHECK(dagu_klog_read(&r2, 0u, out, sizeof(out), &next2, &lost2, &len2) == DAGU_MON_OK);
    CHECK(len2 == 100u && next2 == 100u);

    /* 增量：r1 只读新增的 10 字节。 */
    RingAppendSeq(10u, 100u);
    CHECK(dagu_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 10u);
    CHECK(out[0] == static_cast<char>('a' + (100u % 26u)));
    CHECK(next == 110u);

    /* 回绕：再写 200 字节，r1 从 110 读到 310（跨过环尾）。 */
    RingAppendSeq(200u, 110u);
    CHECK(dagu_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 200u);
    CHECK(out[0] == static_cast<char>('a' + (110u % 26u)));
    CHECK(out[199] == static_cast<char>('a' + (309u % 26u)));
    CHECK(next == 310u);

    /* 继续按段推进 head（每段 <= 环长，这样"总写入字节数"的增量重建是准确的）。 */
    RingAppendSeq(200u, 310u);
    CHECK(dagu_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 200u && next == 510u);
    RingAppendSeq(150u, 510u);
    CHECK(dagu_klog_read(&r1, next, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 150u && next == 660u);

    /* 落后一整圈：游标远小于 head，报 lost 并只交出环里现存的最新 256 字节。 */
    CHECK(dagu_klog_read(&r1, 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 256u);
    CHECK(lost == 404u); /* 660 - 256 */
    CHECK(out[0] == static_cast<char>('a' + (404u % 26u)));
    CHECK(next == 660u);

    /* seek-only：dst == nullptr 只回报 head。 */
    RingAppendSeq(5u, 660u);
    UINT64 seek = 0u;
    CHECK(dagu_klog_read(&r1, 0u, nullptr, 0u, &seek, &lost, &len) == DAGU_MON_OK);
    CHECK(seek == 665u);
    CHECK(len == 0u);

    /* tail：读最后 4 字节。 */
    CHECK(dagu_klog_read(&r1, DAGU_LOG_CURSOR_TAIL, out, 4u, &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 4u);
    CHECK(out[0] == static_cast<char>('a' + (661u % 26u)));
    CHECK(out[3] == static_cast<char>('a' + (664u % 26u)));
    CHECK(next == 665u);

    /* head 查询接口 */
    UINT64 head = 0u;
    CHECK(dagu_klog_head(&r1, &head) == DAGU_MON_OK);
    CHECK(head == 665u);

    /* NUL 空洞：首读跳过，但游标要跨过它（否则下一读会重放）。 */
    RingReset(256u);
    char zeros[50];
    std::memset(zeros, 0, sizeof(zeros));
    RingAppend(zeros, 50u);
    char qs[20];
    for (UINTN i = 0; i < sizeof(qs); ++i) qs[i] = 'q';
    RingAppend(qs, 20u);

    DaguKlogReader r3;
    dagu_klog_reader_init(&r3);
    CHECK(dagu_klog_read(&r3, 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 20u);
    CHECK(out[0] == 'q');
    CHECK(next == 70u);
    CHECK(dagu_klog_read(&r3, next, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 0u);

    /* 退役的环（magic 不对）报 ENODEV，而不是交垃圾数据。 */
    gMb.msg_magic = 0;
    CHECK(dagu_klog_read(&r3, 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_ENODEV);
    gMb.msg_magic = DAGU_KLOG_MSG_MAGIC;
}

/* --------------------------------------------------------------- 日志中心 ----- */

INT32 FakeLogRead(VOID *ctx, UINT64 cursor, CHAR8 *dst, UINTN cap, UINT64 *out_next, UINT64 *out_lost,
                  UINTN *out_len)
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
    return DAGU_MON_OK;
}

void TestLogHub()
{
    dagu_log_hub_reset();
    char buf[512];
    CHECK(dagu_mon_log_list(buf, sizeof(buf)) > 0u);
    CHECK(Contains(buf, "klog\n"));

    DaguLogSourceDesc desc{};
    desc.name = "fake";
    desc.read_fn = &FakeLogRead;
    CHECK(dagu_mon_log_register(&desc));
    CHECK(!dagu_mon_log_register(nullptr));

    char out[64];
    UINT64 next = 0u;
    UINT64 lost = 0u;
    UINTN len = 0u;
    CHECK(dagu_mon_log_read("fake", 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_OK);
    CHECK(len == 10u);
    CHECK(next == 10u);
    CHECK_TEXT(std::string(out, len), "fake-line\n");

    CHECK(dagu_mon_log_read("nosuch", 0u, out, sizeof(out), &next, &lost, &len) ==
          DAGU_MON_ENOENT);

    /* 满槽：klog + 15 个 = 16，第 17 个失败。 */
    DaguLogSourceDesc extra{};
    extra.read_fn = &FakeLogRead;
    char name[16];
    int added = 0;
    for (int i = 0; i < 20; ++i) {
        std::snprintf(name, sizeof(name), "s%d", i);
        extra.name = name;
        if (dagu_mon_log_register(&extra)) ++added;
    }
    CHECK(added == static_cast<int>(DAGU_MON_MAX_LOG_SOURCES) - 2); /* klog + fake 已占 2 */

    CHECK(dagu_mon_log_unregister("fake"));
    CHECK(!dagu_mon_log_unregister("fake"));
    CHECK(dagu_mon_log_read("fake", 0u, out, sizeof(out), &next, &lost, &len) == DAGU_MON_ENOENT);
}

/* ---------------------------------------------------------------- 控制台 ----- */

void TestConsole()
{
    dagu_mon_registry_reset();
    dagu_log_hub_reset();
    RingReset(256u);
    RingAppendSeq(32u, 0u);
    CHECK(dagu_mon_update_u64("vpu.opp", "vpu", "", 1u));
    CHECK(dagu_mon_update_u64("cpu.0.mhz", "cpu", "MHz", 1517u));

    std::string out;
    CHECK(!dagu_mon_handle_command("hud.on", &CaptureOut, &out)); /* 别的家族不认领 */
    CHECK(!dagu_mon_handle_command("stats", &CaptureOut, &out));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.list vpu.", &CaptureOut, &out));
    CHECK(Contains(out, "vpu.opp\tvpu\t\tu64\tr\t1\t1"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.read", &CaptureOut, &out));
    CHECK(Contains(out, "cpu.0.mhz\tcpu\tMHz\t1517"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.logs", &CaptureOut, &out));
    CHECK(Contains(out, "klog"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.log klog tail 8", &CaptureOut, &out));
    CHECK(Contains(out, "next=32"));
    CHECK(Contains(out, "len=8"));
    CHECK(Contains(out, "source=klog"));
    CHECK(Contains(out, "yzabcdef")); /* 尾部 8 字节 = 偏移 24..31 */

    out.clear();
    CHECK(dagu_mon_handle_command("mon.log klog 0 4", &CaptureOut, &out));
    CHECK(Contains(out, "abcd"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.log nosuch", &CaptureOut, &out));
    CHECK(Contains(out, "no such log source"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.log klog bogus 8", &CaptureOut, &out));
    CHECK(Contains(out, "bad args"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.help", &CaptureOut, &out));
    CHECK(Contains(out, "mon.list"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.mask", &CaptureOut, &out));
    CHECK(Contains(out, "vpu=0x1"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.mask vpu 0x3", &CaptureOut, &out));
    CHECK(Contains(out, "mask vpu=0x3"));
    CHECK(dagu_mon_get_mask("vpu") == (DAGU_MON_LVL_BASIC | DAGU_MON_LVL_DETAIL));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.mask vpu", &CaptureOut, &out));
    CHECK(Contains(out, "vpu=0x3"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.mask all 0x1", &CaptureOut, &out));
    CHECK(Contains(out, "mask all=0x1"));

    /* mon.write：只读节点报 -EACCES，RW 节点生效。 */
    out.clear();
    CHECK(dagu_mon_handle_command("mon.write vpu.opp 1", &CaptureOut, &out));
    CHECK(Contains(out, "failed rc=-13"));

    DaguMonNodeDesc rw{};
    rw.path = "hud.enable";
    rw.group = "hud";
    rw.kind = DAGU_MON_PULL;
    rw.level = DAGU_MON_LVL_BASIC;
    rw.perms = DAGU_MON_PERM_RW;
    rw.write_fn = &WriteLevel;
    CHECK(dagu_mon_register(&rw));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.write hud.enable 1234", &CaptureOut, &out));
    CHECK(Contains(out, "write hud.enable ok"));

    out.clear();
    CHECK(dagu_mon_handle_command("mon.what", &CaptureOut, &out));
    CHECK(Contains(out, "unknown command"));
}

/* ------------------------------------------------------------------- HUD ----- */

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
                          DaguMonReadU64Fn fn)
{
    DaguMonNodeDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = DAGU_MON_PULL;
    desc.level = level;
    desc.read_u64_fn = fn;
    CHECK(dagu_mon_register(&desc));
}

void RegisterPushU64Level(const char *path, const char *group, const char *unit, UINT32 level,
                          UINT64 value)
{
    DaguMonNodeDesc desc{};
    desc.path = path;
    desc.group = group;
    desc.unit = unit;
    desc.kind = DAGU_MON_U64;
    desc.level = level;
    CHECK(dagu_mon_register(&desc));
    CHECK(dagu_mon_update_u64(path, group, unit, value));
}

void TestHud()
{
    dagu_mon_registry_reset();
    /* 先把掩码全开把节点（含 DETAIL/DEBUG 的 Push 初值）注册进去；随后回到默认 BASIC
     * 验证"关闭态不采样"。 */
    CHECK(dagu_mon_set_mask(nullptr, DAGU_MON_LVL_ALL));

    /* BASIC：任何掩码下都读得到，HUD 的两行主要靠它们。 */
    RegisterPullU64Level("sys.uptime_ms", "sys", "ms", DAGU_MON_LVL_BASIC, &ReadUptimeCb);
    CHECK(dagu_mon_update_u64("gpu.active", "gpu", "", 1u));
    CHECK(dagu_mon_update_u64("gpu.freq_mhz", "gpu", "MHz", 670u));
    CHECK(dagu_mon_update_u64("cpu.0.freq_mhz", "cpu", "MHz", 1517u));
    CHECK(dagu_mon_update_u64("cpu.4.freq_mhz", "cpu", "MHz", 710u));
    CHECK(dagu_mon_update_u64("cpu.7.freq_mhz", "cpu", "MHz", 845u));
    CHECK(dagu_mon_update_u64("mem.free_kb", "mem", "KB", 359424u));
    CHECK(dagu_mon_update_u64("mem.wired_kb", "mem", "KB", 122880u));
    CHECK(dagu_mon_update_u64("disp.bl.level", "disp", "", 2047u));

    /* DETAIL / DEBUG：默认关闭，HUD 应优雅显示 "--" 而不是撒谎的 0。 */
    RegisterPullU64Level("disp.panel.vsync", "disp", "", DAGU_MON_LVL_DETAIL, &ReadVsyncCb);
    RegisterPullU64Level("gpu.busy_ticks", "gpu", "tick", DAGU_MON_LVL_DEBUG, &ReadGpuBusyCb);
    RegisterPushU64Level("disp.panel.copy_us_last", "disp", "us", DAGU_MON_LVL_DEBUG, 8000u);
    RegisterPushU64Level("disp.bl.max", "disp", "", DAGU_MON_LVL_DETAIL, 2047u);

    /* 回到默认：只有 BASIC 生效。 */
    CHECK(dagu_mon_set_mask(nullptr, DAGU_MON_LVL_BASIC));

    constexpr UINT32 kW = 1000u;
    constexpr UINT32 kH = 300u;
    constexpr UINT32 kStride = kW * 4u;
    std::vector<UINT8> fb(static_cast<size_t>(kStride) * kH, 0u);

    dagu_hud_init(); /* 同时注册 hud.enable（RW/BASIC） */

    /* ---- hud.enable：v2.1 的 RW 样板 ---- */
    UINT64 enabled = 99u;
    CHECK(dagu_mon_read_u64("hud.enable", &enabled));
    CHECK(enabled == 0u);
    CHECK(dagu_mon_write("hud.enable", "1", 1u) == DAGU_MON_OK);
    CHECK(dagu_hud_is_enabled() == 1u);
    CHECK(dagu_mon_write("hud.enable", "0", 1u) == DAGU_MON_OK);
    CHECK(dagu_hud_is_enabled() == 0u);
    CHECK(dagu_mon_write("hud.enable", "x", 1u) == DAGU_MON_EINVAL);
    CHECK(dagu_mon_write("hud.enable", "11", 2u) == DAGU_MON_EINVAL);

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
    CHECK(dagu_mon_set_mask(nullptr, DAGU_MON_LVL_ALL));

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
    CHECK(!dagu_hud_handle_command("mon.read", &CaptureOut, &out));
    CHECK(dagu_hud_handle_command("hud.help", &CaptureOut, &out));
    CHECK(Contains(out, "hud.on"));

    CHECK(dagu_hud_handle_command("hud.off", &CaptureOut, &out));
    CHECK(dagu_hud_is_enabled() == 0u);
}

} /* namespace */

int main()
{
    TestNodes();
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
        std::fprintf(stderr, "test_dagu_monitor: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("test_dagu_monitor: ok (10 groups)\n");
    return 0;
}
