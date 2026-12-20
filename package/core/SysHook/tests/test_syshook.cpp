/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for package/core/SysHook —— 内核侧 Hook 编排的全路径（不需要设备、内核或 XNU 头）。
 *
 * 这套测试的存在理由：SysHook 的代码路径只在"开机预 launchd、pid 1、单线程、Data 卷刚可读"
 * 这几十毫秒里跑一次，跑错的代价是**开不了机**。所以这里用假 `SysHookKernelOps` 把每个分支
 * 都跑一遍，其中三条是砖机级：
 *
 *   1. `hooks.manifest` 被写坏（魔数错/空表）→ 必须回退编译进 Profile 的内置 6 条硬表，
 *      而不是"什么都不挂"（那样 GUI/音频/蓝牙全没了）；
 *   2. 坏行/路径穿越/超长字段 → 只跳过那一行，绝不把 `..` 或任意目录递进 union_mount；
 *   3. `syshook=0` / `syshook-skip=` → 必须真的不挂（应急排障闸门），且状态表能如实回报。
 *
 * 另一半是跨模块契约：
 *   - `hook.<name>.stage/status` / `hook.count` / `hook.failed` 六个 HWMonitor 节点的
 *     path/group/kind/level 必须与 §3.4 一致（这里链接**真实** HwMonRegistry.cpp，不是 stub）；
 *   - `dagu_syshook_sandbox_clients()` 的每一项必须能进 `proc_selfname()` 的 **16 字符**比较
 *     窗口（`iokit/Kernel/IOUserClient.cpp:4341-4364`）：无空白、无空项、无重复、
 *     截断前缀唯一；内置挂载表逐字段等于 4 条 `dagu-*-mount.patch` 的语义。
 *
 * 构建/运行：package/core/SysHook/tests/run-host-tests.sh（ASan + UBSan + -Werror）。
 */
#include "SysHook.h"
#include "core/SysHookManifest.h"
#include "profiles/SysHookProfile.h"

#include "hwmonitor/HWMonitor.h"
#include "hwmonitor/core/HwMonRegistry.h"

#include <cstdio>
#include <cstring>

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

static VOID CheckEqU(UINTN actual, UINTN expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %u, want %u)\n", what, (unsigned)actual, (unsigned)expected);
        gFailures++;
    }
}

static VOID CheckEqI(INT32 actual, INT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got %d, want %d)\n", what, (int)actual, (int)expected);
        gFailures++;
    }
}

static VOID CheckStr(const CHAR8 *actual, const CHAR8 *expected, const CHAR8 *what)
{
    gChecks++;
    const BOOL ok = (actual != nullptr) && (expected != nullptr) &&
                    std::strcmp(actual, expected) == 0;
    if (!ok) {
        std::printf("FAIL %s (got \"%s\", want \"%s\")\n", what,
                    actual != nullptr ? actual : "<null>",
                    expected != nullptr ? expected : "<null>");
        gFailures++;
    }
}

static VOID CheckContains(const CHAR8 *haystack, const CHAR8 *needle, const CHAR8 *what)
{
    gChecks++;
    const BOOL ok = (haystack != nullptr) && (std::strstr(haystack, needle) != nullptr);
    if (!ok) {
        std::printf("FAIL %s (\"%s\" in \"%s\")\n", what, needle,
                    haystack != nullptr ? haystack : "<null>");
        gFailures++;
    }
}

/* ---------------------------------------------------------------------------------------------
 * 假内核：记录每次 union_mount 的入参（并检查长度含 NUL、scratch 透传），
 * 按 src 查一张"剧本表"决定返回的 stage/status。 */

struct FakeCall {
    CHAR8 src[SYSHOOK_MAX_PATH];
    CHAR8 point[SYSHOOK_MAX_POINT];
    CHAR8 keeper[SYSHOOK_MAX_PATH];
    CHAR8 probe[SYSHOOK_MAX_PATH];
    UINTN srcSize;
    UINTN pointSize;
    UINTN srcLen;   /* 调用方传的 source_size 是否等于 strlen+1 的判据 */
    UINTN pointLen;
    UINT64 scratch;
    VOID *proc;
};

struct StagePlan {
    const CHAR8 *src;
    INT32 stage;
    INT32 status;
};

struct BootArg {
    const CHAR8 *name;
    UINT32 value;
};

static const UINT64 kFakeScratch = 0x600u;

struct FakeOps {
    FakeCall calls[SYSHOOK_MAX_MOUNTS];
    UINTN callCount;
    INT32 readRc;
    const CHAR8 *manifest;
    BOOL useReadFile;
    BOOL useUnionMount;
    UINTN readCalls;
    CHAR8 readPath[SYSHOOK_MAX_PATH];
    StagePlan plans[8];
    UINTN planCount;
    BootArg args[8];
    UINTN argCount;
    BOOL skipArg;
    CHAR8 skipList[SYSHOOK_MAX_PATH];
    CHAR8 logs[8192];
    UINTN logLen;
};

static FakeOps gFake;
static VOID *const kFakeProc = reinterpret_cast<VOID *>(static_cast<UINTN>(0xC0FFEEu));

static INT32 PlanFor(const CHAR8 *src, INT32 *status)
{
    for (UINTN i = 0; i < gFake.planCount; i++) {
        if (std::strcmp(gFake.plans[i].src, src) == 0) {
            *status = gFake.plans[i].status;
            return gFake.plans[i].stage;
        }
    }
    *status = 0;
    return 5;
}

static VOID FakeUnionMount(VOID *proc, UINT64 scratch, const CHAR8 *source, UINTN sourceSize,
                           const CHAR8 *point, UINTN pointSize, const CHAR8 *keeper,
                           const CHAR8 *probe, INT32 *outStage, INT32 *outStatus)
{
    if (gFake.callCount >= SYSHOOK_MAX_MOUNTS) {
        return;
    }
    FakeCall &call = gFake.calls[gFake.callCount++];
    std::snprintf(call.src, sizeof(call.src), "%s", source);
    std::snprintf(call.point, sizeof(call.point), "%s", point);
    std::snprintf(call.keeper, sizeof(call.keeper), "%s", keeper);
    std::snprintf(call.probe, sizeof(call.probe), "%s", probe);
    call.srcSize = sourceSize;
    call.pointSize = pointSize;
    call.srcLen = std::strlen(source) + 1u;
    call.pointLen = std::strlen(point) + 1u;
    call.scratch = scratch;
    call.proc = proc;
    *outStage = PlanFor(source, outStatus);
}

static INT32 FakeReadFile(VOID *, const CHAR8 *path, CHAR8 *buf, UINTN cap, UINTN *outLen)
{
    gFake.readCalls++;
    std::snprintf(gFake.readPath, sizeof(gFake.readPath), "%s", path);
    if (gFake.readRc != 0) {
        return gFake.readRc;
    }
    const UINTN len = std::strlen(gFake.manifest);
    if (len + 1u > cap) {
        return -63; /* ENAMETOOLONG：read_file 契约要求调用方给够缓冲 */
    }
    std::memcpy(buf, gFake.manifest, len + 1u);
    if (outLen != nullptr) {
        *outLen = len;
    }
    return 0;
}

static BOOL FakeBootArgU32(const CHAR8 *name, UINT32 *out)
{
    for (UINTN i = 0; i < gFake.argCount; i++) {
        if (std::strcmp(gFake.args[i].name, name) == 0) {
            *out = gFake.args[i].value;
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL FakeBootArgStr(const CHAR8 *name, CHAR8 *buf, UINTN cap)
{
    if (!gFake.skipArg || std::strcmp(name, "syshook-skip") != 0) {
        return FALSE;
    }
    std::snprintf(buf, cap, "%s", gFake.skipList);
    return TRUE;
}

static VOID FakeLog(const CHAR8 *line)
{
    const UINTN len = std::strlen(line);
    if (gFake.logLen + len + 2u > sizeof(gFake.logs)) {
        return;
    }
    std::memcpy(gFake.logs + gFake.logLen, line, len);
    gFake.logLen += len;
    gFake.logs[gFake.logLen++] = '\n';
    gFake.logs[gFake.logLen] = '\0';
}

static SysHookKernelOps FakeOpsTable()
{
    SysHookKernelOps ops{};
    ops.union_mount = FakeUnionMount;
    ops.read_file = gFake.useReadFile ? FakeReadFile : nullptr;
    ops.boot_arg_u32 = FakeBootArgU32;
    ops.boot_arg_str = FakeBootArgStr;
    ops.log_line = FakeLog;
    return ops;
}

/* 每个用例从干净的假内核 + 干净的 HWMonitor 注册表开始（真 registry，不是 stub）。 */
static VOID BeginCase(VOID)
{
    std::memset(&gFake, 0, sizeof(gFake));
    gFake.manifest = nullptr;
    gFake.readRc = -2; /* ENOENT：默认走内置硬表 */
    gFake.useReadFile = TRUE;
    gFake.useUnionMount = TRUE;
    dagu_syshook_reset_for_test();
    hw_mon_registry_reset();
}

/* 内置表的四条 addon 行保留 4 条 patch 的 boot-arg 语义：audio-addon / bt-addon / wifi-addon
 * 必须存在且 == 1，否则那四条不挂（lockdown 的 boot_arg 是 "-"，永远挂）。这里把它们全打开，
 * 让"内置表 == 今日 6 条挂载"的对比成立；缺参数的行为由 BuiltinBootArgParity 单独覆盖。 */
static VOID EnableAddonArgs(VOID)
{
    static const CHAR8 *const names[] = { "audio-addon", "bt-addon", "wifi-addon" };

    for (UINTN i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        gFake.args[gFake.argCount].name = names[i];
        gFake.args[gFake.argCount].value = 1u;
        gFake.argCount++;
    }
}

/* 内置挂载表的黄金值：与 task 规格 / 4 条 dagu-*-mount.patch 的 6 条一一对应。 */
struct GoldenRow {
    const CHAR8 *name;
    const CHAR8 *bootArg;
    const CHAR8 *src;
    const CHAR8 *target;
    const CHAR8 *keeper;
    const CHAR8 *probe;
};

static const GoldenRow kGoldenRows[6] = {
    { "audio.hal", "audio-addon", "/private/var/ngpu/audio",
      "/System/Library/Audio/Plug-Ins/HAL",
      "/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver",
      "/System/Library/Audio/Plug-Ins/HAL/DaguAudio.driver/Info.plist" },
    { "lockdown", "-", "/private/var/ngpu/lockdown", "/usr/libexec", "/usr/libexec/amfid",
      "/usr/libexec/lockdownd" },
    { "bt.lib", "bt-addon", "/private/var/ngpu/bt-lib", "/usr/lib", "/usr/lib/dyld",
      "/usr/lib/QcaBTType0.dylib" },
    { "bt.bin", "bt-addon", "/private/var/ngpu/bt-bin", "/usr/sbin", "/usr/sbin/notifyd",
      "/usr/sbin/BlueTool" },
    { "wifi.bin", "wifi-addon", "/private/var/ngpu/wifi-bin", "/usr/libexec",
      "/usr/libexec/launchd_cache_loader", "/usr/libexec/unixnu-wpa_supplicant" },
    { "wifi.xpc", "wifi-addon", "/private/var/ngpu/xpc", "/System/Library/xpc",
      "/System/Library/xpc/extensions.plist", "/System/Library/xpc/launchd.plist" },
};

/* ---- 清单文本构造 ---- */
static CHAR8 gText[SYSHOOK_MANIFEST_MAX];
static UINTN gTextLen;

static VOID TextReset(VOID)
{
    gTextLen = 0u;
    gText[0] = '\0';
}

static VOID TextAdd(const CHAR8 *text)
{
    const UINTN len = std::strlen(text);
    if (gTextLen + len + 1u > sizeof(gText)) {
        return;
    }
    std::memcpy(gText + gTextLen, text, len);
    gTextLen += len;
    gText[gTextLen] = '\0';
}

static VOID TextRow(const CHAR8 *name, const CHAR8 *bootArg, const CHAR8 *src,
                    const CHAR8 *target, const CHAR8 *keeper, const CHAR8 *probe,
                    const CHAR8 *eol)
{
    TextAdd(name);
    TextAdd("\t");
    TextAdd(bootArg);
    TextAdd("\t");
    TextAdd(src);
    TextAdd("\t");
    TextAdd(target);
    TextAdd("\t");
    TextAdd(keeper);
    TextAdd("\t");
    TextAdd(probe);
    TextAdd(eol);
}

static VOID TextGoldenRows(const CHAR8 *eol)
{
    for (UINTN i = 0; i < 6u; i++) {
        TextRow(kGoldenRows[i].name, kGoldenRows[i].bootArg, kGoldenRows[i].src,
                kGoldenRows[i].target, kGoldenRows[i].keeper, kGoldenRows[i].probe, eol);
    }
}

static VOID TextSixLineManifest(const CHAR8 *eol)
{
    TextAdd("# SYSHOOK-MANIFEST v1");
    TextAdd(eol);
    TextAdd("# 字段: name\tboot_arg\tsrc\ttarget\tkeeper\tprobe");
    TextAdd(eol);
    TextAdd(eol);
    TextGoldenRows(eol);
    TextAdd("# 末尾注释");
    TextAdd(eol);
}

/* 解析 checklist：把 gText 交给真正的解析器。 */
static INT32 ParseText(SysHookManifestInfo *info, UINTN cap)
{
    static SysHookManifestEntry entries[SYSHOOK_MAX_MOUNTS];
    std::memset(entries, 0, sizeof(entries));
    return SysHookManifestParse(gText, std::strlen(gText), entries, cap, info);
}

/* ---------------------------------------------------------------------------------------------
 * 1. 解析器：合法清单（LF / CRLF / 尾注释 / 无尾换行）。 */
static VOID ManifestValid(VOID)
{
    SysHookManifestInfo info{};

    TextReset();
    TextSixLineManifest("\r\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK, "CRLF manifest parses");
    CheckEqU(info.count, 6u, "CRLF manifest yields the six rows");
    CheckEqU(info.bad_lines, 0u, "CRLF manifest has no bad lines");
    Check(info.magic_ok, "CRLF manifest magic accepted");

    TextReset();
    TextSixLineManifest("\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK, "LF manifest parses");
    CheckEqU(info.count, 6u, "LF manifest yields the six rows");
    CheckEqU(info.bad_lines, 0u, "LF manifest has no bad lines");

    /* 逐字段核对，防止"能解析但字段串位"这种最隐蔽的错误。 */
    {
        static SysHookManifestEntry entries[SYSHOOK_MAX_MOUNTS];
        SysHookZero(entries, sizeof(entries));
        (VOID)SysHookManifestParse(gText, std::strlen(gText), entries, SYSHOOK_MAX_MOUNTS, &info);
        for (UINTN i = 0; i < 6u; i++) {
            CheckStr(entries[i].name, kGoldenRows[i].name, "parsed name matches golden");
            CheckStr(entries[i].boot_arg, kGoldenRows[i].bootArg, "parsed boot_arg matches golden");
            CheckStr(entries[i].src, kGoldenRows[i].src, "parsed src matches golden");
            CheckStr(entries[i].target, kGoldenRows[i].target, "parsed target matches golden");
            CheckStr(entries[i].keeper, kGoldenRows[i].keeper, "parsed keeper matches golden");
            CheckStr(entries[i].probe, kGoldenRows[i].probe, "parsed probe matches golden");
        }
    }

    /* 最后一行没有换行符也要认。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("solo", "-", "/private/var/ngpu/solo", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/solo.dylib", "");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK,
             "manifest without trailing newline parses");
    CheckEqU(info.count, 1u, "manifest without trailing newline keeps its row");

    /* 魔数行尾随空格可接受。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1   \n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK,
             "magic with trailing spaces is accepted");

    /* 只有魔数 = 合法但空表（调用方决定是否回退）。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK, "magic-only manifest parses");
    CheckEqU(info.count, 0u, "magic-only manifest has zero rows");
}

/* ---------------------------------------------------------------------------------------------
 * 2. 解析器：恶意/写坏的清单。 */
static VOID ManifestHostile(VOID)
{
    SysHookManifestInfo info{};

    TextReset();
    TextAdd("SYSHOOK-MANIFEST v1\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL, "missing '#' rejected");
    Check(!info.magic_ok, "missing '#' leaves magic_ok false");
    CheckEqU(info.count, 0u, "missing '#' yields no rows");

    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v2\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL, "v2 magic rejected");

    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1x\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL,
             "magic with trailing junk rejected");

    TextReset();
    TextAdd("# a comment before the magic\n# SYSHOOK-MANIFEST v1\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL,
             "comment before magic rejected (magic must be line 1)");

    TextReset();
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL, "empty text rejected");
    Check(!info.magic_ok, "empty text leaves magic_ok false");

    TextReset();
    TextAdd("   \n\t\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EINVAL,
             "whitespace-only text rejected");

    /* 列数不对：5 列与 7 列都是坏行，但魔数仍在 → EOK + bad_lines。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextAdd("short\t-\t/private/var/ngpu/a\t/usr/lib\t/usr/lib/dyld\n");
    TextAdd("long\t-\t/private/var/ngpu/a\t/usr/lib\t/usr/lib/dyld\t/usr/lib/x\textra\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK, "bad column counts keep magic");
    CheckEqU(info.count, 0u, "bad column counts accept no rows");
    CheckEqU(info.bad_lines, 2u, "both bad column counts are counted");

    /* name 白名单。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("Upper", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("with/slash", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("with space", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "-", "/private/var/ngpu/a", "/usr/lib",
            "/usr/lib/dyld", "/usr/lib/x", "\n"); /* 32 B > 31 */
    TextRow("ok-name_1.x", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    CheckEqI(ParseText(&info, SYSHOOK_MAX_MOUNTS), SYSHOOK_EOK, "name whitelist parses magic");
    CheckEqU(info.count, 1u, "only the legal name is accepted");
    CheckEqU(info.bad_lines, 5u, "five illegal names are counted");

    /* name 恰好 31 B 合法（边界）。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "-", "/private/var/ngpu/a", "/usr/lib",
            "/usr/lib/dyld", "/usr/lib/x", "\n"); /* 31 B */
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 1u, "31-byte name is accepted");

    /* boot_arg 白名单。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("a", "bt-addon", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("b", "BT_Addon.1", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("c", "bad/arg", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("d", "", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("e", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "/private/var/ngpu/a", "/usr/lib",
            "/usr/lib/dyld", "/usr/lib/x", "\n");
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 2u, "only legal boot args are accepted");
    CheckEqU(info.bad_lines, 3u, "three illegal boot args are counted");

    /* src 必须落在 Data 自己的目录，且不许穿越。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("a", "-", "/System/Library/x", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("b", "-", "/private/var/ngpu/../System", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    TextRow("c", "-", "private/var/ngpu/x", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("d", "-", "/private/var/ngpu/", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n"); /* 前缀后为空 */
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 0u, "illegal src values are all rejected");
    CheckEqU(info.bad_lines, 4u, "four illegal src values are counted");

    /* target/keeper/probe：必须绝对、无 ..，长度上限不同。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("a", "-", "/private/var/ngpu/a", "relative", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("b", "-", "/private/var/ngpu/a", "/usr/lib", "relative", "/usr/lib/x", "\n");
    TextRow("c", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "relative", "\n");
    TextRow("d", "-", "/private/var/ngpu/a", "/usr/../etc", "/usr/lib/dyld", "/usr/lib/x", "\n");
    TextRow("e", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/../x", "/usr/lib/x", "\n");
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 0u, "relative and traversal paths are rejected");
    CheckEqU(info.bad_lines, 5u, "five illegal paths are counted");

    /* 长度边界：target 223 B 可以，224 B 不行；keeper/probe/src 159 B 可以，160 B 不行。 */
    {
        static CHAR8 target[SYSHOOK_MAX_POINT + 2u];
        static CHAR8 path160[SYSHOOK_MAX_PATH + 2u];

        std::memset(target, 'a', sizeof(target));
        target[0] = '/';
        target[223] = '\0'; /* 223 B 内容 */
        std::memset(path160, 'a', sizeof(path160));
        path160[0] = '/';
        path160[159] = '\0'; /* 159 B 内容 */

        TextReset();
        TextAdd("# SYSHOOK-MANIFEST v1\n");
        TextRow("t223", "-", "/private/var/ngpu/a", target, "/usr/lib/dyld", "/usr/lib/x", "\n");
        (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
        CheckEqU(info.count, 1u, "223-byte target is accepted (上限是 < 224)");

        target[223] = 'a';
        target[224] = '\0'; /* 224 B 内容 */
        TextReset();
        TextAdd("# SYSHOOK-MANIFEST v1\n");
        TextRow("t224", "-", "/private/var/ngpu/a", target, "/usr/lib/dyld", "/usr/lib/x", "\n");
        (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
        CheckEqU(info.count, 0u, "224-byte target is rejected");

        TextReset();
        TextAdd("# SYSHOOK-MANIFEST v1\n");
        TextRow("k159", "-", "/private/var/ngpu/a", "/usr/lib", path160, path160, "\n");
        (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
        CheckEqU(info.count, 1u, "159-byte keeper/probe accepted");

        path160[159] = 'a';
        path160[160] = '\0';
        TextReset();
        TextAdd("# SYSHOOK-MANIFEST v1\n");
        TextRow("k160", "-", "/private/var/ngpu/a", "/usr/lib", path160, "/usr/lib/x", "\n");
        (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
        CheckEqU(info.count, 0u, "160-byte keeper rejected");
    }

    /* 控制字符（\r 以外的 CR 是被当行尾剥掉的，这里用 0x01 与 DEL）。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("ctl", "-", "/private/var/ngpu/\x01", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 0u, "control character in src is rejected");

    /* 容量：第 25 条起算坏行，前 24 条保留。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    for (UINTN i = 0; i < 25u; i++) {
        CHAR8 name[SYSHOOK_MAX_NAME];
        std::snprintf(name, sizeof(name), "hook%u", (unsigned)i);
        TextRow(name, "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    }
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, SYSHOOK_MAX_MOUNTS, "capacity clamp keeps exactly SYSHOOK_MAX_MOUNTS rows");
    CheckEqU(info.bad_lines, 1u, "the 25th row is counted as bad");

    /* 好行夹坏行：坏行只跳过自己。 */
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextAdd("bad\t-\t/private/var/ngpu/a\t/usr/lib\n");
    TextRow("good", "-", "/private/var/ngpu/a", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x", "\n");
    (VOID)ParseText(&info, SYSHOOK_MAX_MOUNTS);
    CheckEqU(info.count, 1u, "a bad line does not stop later good lines");
    CheckEqU(info.bad_lines, 1u, "the bad line is counted once");

    /* NULL 入参：解析器不崩。 */
    CheckEqI((INT32)SysHookManifestParse(nullptr, 0u, nullptr, 0u, nullptr), SYSHOOK_EINVAL,
             "null parser arguments are rejected without crashing");
}

/* ---------------------------------------------------------------------------------------------
 * 3. syshook-skip= 的 token 匹配语义（精确匹配，不是前缀）。 */
static VOID SkipListSemantics(VOID)
{
    const CHAR8 list[] = "bt.lib, wifi.xpc ,audio.hal";

    Check(SysHookListContains(list, sizeof(list) - 1u, "bt.lib"), "skip list matches first token");
    Check(SysHookListContains(list, sizeof(list) - 1u, "wifi.xpc"),
          "skip list trims spaces around a token");
    Check(SysHookListContains(list, sizeof(list) - 1u, "audio.hal"), "skip list matches last token");
    Check(!SysHookListContains(list, sizeof(list) - 1u, "bt"),
          "skip list does not match a prefix of a name");
    Check(!SysHookListContains(list, sizeof(list) - 1u, "audio.hal.x"),
          "skip list does not match a longer name");
    Check(!SysHookListContains("", 0u, "bt.lib"), "empty skip list matches nothing");
    Check(!SysHookListContains(list, sizeof(list) - 1u, ""), "empty name never matches");
}

/* ---------------------------------------------------------------------------------------------
 * 4. 内置硬表兜底：ENOENT / 没有 read_file / 坏魔数 / 空清单都回退 6 条，并真的全部挂上。 */
static VOID BuiltinFallback(VOID)
{
    SysHookKernelOps ops;
    UINTN attempted;

    /* 4a. -ENOENT（旧 addon.bin、尚未跑 compose-hooks.py 的常态）。 */
    BeginCase();
    gFake.readRc = -2;
    EnableAddonArgs();
    ops = FakeOpsTable();
    attempted = (UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops);
    CheckEqU(attempted, 6u, "ENOENT falls back to the six builtin mounts");
    CheckStr(SysHookMountMode(), "builtin", "ENOENT records mode=builtin");
    CheckEqU(gFake.callCount, 6u, "all six builtin rows reach union_mount");
    CheckEqU(gFake.readCalls, 1u, "read_file is called exactly once");
    CheckStr(gFake.readPath, SYSHOOK_MANIFEST_PATH, "read_file gets the fixed manifest path");
    for (UINTN i = 0; i < 6u && i < gFake.callCount; i++) {
        CheckStr(gFake.calls[i].src, kGoldenRows[i].src, "builtin src matches the patch");
        CheckStr(gFake.calls[i].point, kGoldenRows[i].target, "builtin target matches the patch");
        CheckStr(gFake.calls[i].keeper, kGoldenRows[i].keeper, "builtin keeper matches the patch");
        CheckStr(gFake.calls[i].probe, kGoldenRows[i].probe, "builtin probe matches the patch");
    }
    for (UINTN i = 0; i < gFake.callCount; i++) {
        CheckEqU(gFake.calls[i].srcSize, gFake.calls[i].srcLen,
                 "source_size includes the trailing NUL (sizeof semantics)");
        CheckEqU(gFake.calls[i].pointSize, gFake.calls[i].pointLen,
                 "point_size includes the trailing NUL");
        Check(gFake.calls[i].scratch == kFakeScratch, "scratch is passed through untouched");
        Check(gFake.calls[i].proc == kFakeProc, "proc_ctx is passed through untouched");
    }
    CheckContains(gFake.logs, "[syshook] mode=builtin total=6 failed=0",
                  "fallback logs the mode/total/failed summary");

    /* 4b. ops 里根本没有 read_file 回调。 */
    BeginCase();
    gFake.useReadFile = FALSE;
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "no read_file callback still mounts the builtin six");
    CheckStr(SysHookMountMode(), "builtin", "no read_file records mode=builtin");

    /* 4c. 魔数非法 → WARN + 仍然回退内置表（不是"什么都不挂"）。 */
    BeginCase();
    gFake.readRc = 0;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v9\n");
    TextRow("evil", "-", "/private/var/ngpu/evil", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
            "\n");
    gFake.manifest = gText;
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "bad magic falls back to the builtin six");
    CheckStr(SysHookMountMode(), "builtin", "bad magic records mode=builtin");
    CheckContains(gFake.logs, "WARN manifest magic rejected", "bad magic is logged as a warning");
    Check(gFake.callCount == 6u && std::strcmp(gFake.calls[0].src, kGoldenRows[0].src) == 0,
          "bad magic never executes the manifest row");

    /* 4d. 合法魔数但零条目 → WARN + 回退（更像写坏，而不是"有意全禁"）。 */
    BeginCase();
    gFake.readRc = 0;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n# nothing here\n");
    gFake.manifest = gText;
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "empty manifest falls back to the builtin six");
    CheckContains(gFake.logs, "WARN manifest empty", "empty manifest is logged as a warning");

    /* 4e. 合法清单：只用清单条目，不碰内置表。 */
    BeginCase();
    gFake.readRc = 0;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("only.one", "-", "/private/var/ngpu/only", "/opt", "/opt/keeper", "/opt/probe",
            "\n");
    gFake.manifest = gText;
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 1u,
             "a valid manifest mounts only its own rows");
    CheckStr(SysHookMountMode(), "manifest", "valid manifest records mode=manifest");
    CheckEqU(gFake.callCount, 1u, "only the manifest row reached union_mount");
    CheckStr(gFake.calls[0].src, "/private/var/ngpu/only", "manifest src is used verbatim");
    CheckContains(gFake.logs, "[syshook] mode=manifest total=1 failed=0",
                  "manifest summary logs mode=manifest");

    /* 4f. 缺 addon boot args：内置表只挂 boot_arg == "-" 的 lockdown，与 4 条 patch 的
     * "boot arg 不存在就不挂"逐条等价（不是"全挂"，也不是"全不挂"）。 */
    BeginCase();
    gFake.readRc = -2;
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 1u,
             "without addon boot args only the ungated lockdown row mounts");
    CheckEqU(gFake.callCount, 1u, "one row reaches union_mount without addon boot args");
    CheckStr(gFake.calls[0].src, "/private/var/ngpu/lockdown",
             "the ungated builtin row is the lockdown one");
    CheckContains(gFake.logs, "[syshook] audio.hal stage=0 status=0 skipped(boot-arg)",
                  "missing audio-addon is logged as a boot-arg skip");
}

/* ---------------------------------------------------------------------------------------------
 * 5. 全局闸：syshook=0。 */
static VOID DisabledGate(VOID)
{
    SysHookKernelOps ops;
    UINT64 count = 123u;
    UINT64 failed = 123u;

    BeginCase();
    gFake.args[gFake.argCount].name = "syshook";
    gFake.args[gFake.argCount].value = 0u;
    gFake.argCount++;
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 0u,
             "syshook=0 mounts nothing");
    CheckStr(SysHookMountMode(), "disabled", "syshook=0 records mode=disabled");
    CheckEqU(gFake.callCount, 0u, "syshook=0 never calls union_mount");
    CheckEqU(gFake.readCalls, 0u, "syshook=0 does not even read the manifest");
    CheckEqU(SysHookMountRecordCount(), 0u, "syshook=0 leaves an empty status table");
    CheckContains(gFake.logs, "[syshook] mode=disabled total=0 failed=0",
                  "syshook=0 logs the disabled summary");
    Check(hw_mon_read_u64_force("hook.count", &count), "hook.count is published even when disabled");
    CheckEqU((UINTN)count, 0u, "hook.count is zero when disabled");
    Check(hw_mon_read_u64_force("hook.failed", &failed), "hook.failed is published when disabled");
    CheckEqU((UINTN)failed, 0u, "hook.failed is zero when disabled");

    /* syshook=1（显式）等于默认：正常挂。 */
    BeginCase();
    gFake.args[gFake.argCount].name = "syshook";
    gFake.args[gFake.argCount].value = 1u;
    gFake.argCount++;
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "syshook=1 keeps the builtin six");
}

/* ---------------------------------------------------------------------------------------------
 * 6. 单条应急闸：syshook-skip=。 */
static VOID SkipGate(VOID)
{
    SysHookKernelOps ops;
    INT32 stage = 77;
    INT32 status = 77;
    UINT64 count = 0u;

    BeginCase();
    gFake.skipArg = TRUE;
    std::snprintf(gFake.skipList, sizeof(gFake.skipList), "bt.bin,wifi.xpc");
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 4u,
             "syshook-skip removes exactly the listed rows");
    CheckEqU(gFake.callCount, 4u, "skipped rows never reach union_mount");
    for (UINTN i = 0; i < gFake.callCount; i++) {
        Check(std::strcmp(gFake.calls[i].src, "/private/var/ngpu/bt-bin") != 0,
              "skipped bt.bin is not mounted");
        Check(std::strcmp(gFake.calls[i].src, "/private/var/ngpu/xpc") != 0,
              "skipped wifi.xpc is not mounted");
    }
    Check(dagu_syshook_get_mount_status("bt.bin", &stage, &status), "skipped row is still recorded");
    CheckEqI(stage, 0, "skipped row keeps stage 0");
    CheckEqI(status, 0, "skipped row keeps status 0");
    CheckContains(gFake.logs, "[syshook] bt.bin stage=0 status=0 skipped(skip-list)",
                  "skipped row says why it was skipped");
    Check(hw_mon_read_u64_force("hook.count", &count), "hook.count readable after a skip");
    CheckEqU((UINTN)count, 4u, "hook.count counts only attempted rows");
    CheckEqU(SysHookMountRecordCount(), 6u, "the status table still lists every manifest row");

    /* 不是前缀匹配：skip "bt" 一条都不跳。 */
    BeginCase();
    gFake.skipArg = TRUE;
    std::snprintf(gFake.skipList, sizeof(gFake.skipList), "bt");
    EnableAddonArgs();
    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "skip list is exact-match, not a prefix match");
}

/* ---------------------------------------------------------------------------------------------
 * 7. 逐条 boot arg 门控（Phase 1 过渡语义：存在且 == 1）。 */
static VOID BootArgGate(VOID)
{
    SysHookKernelOps ops;
    INT32 stage = 77;

    BeginCase();
    gFake.readRc = 0;
    gFake.useReadFile = TRUE;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("on", "audio-addon", "/private/var/ngpu/on", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/on", "\n");
    TextRow("off", "bt-addon", "/private/var/ngpu/off", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/off", "\n");
    TextRow("zero", "wifi-addon", "/private/var/ngpu/zero", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/zero", "\n");
    TextRow("nogate", "-", "/private/var/ngpu/nogate", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/nogate", "\n");
    gFake.manifest = gText;
    gFake.args[gFake.argCount].name = "audio-addon";
    gFake.args[gFake.argCount].value = 1u;
    gFake.argCount++;
    gFake.args[gFake.argCount].name = "wifi-addon";
    gFake.args[gFake.argCount].value = 0u;
    gFake.argCount++;

    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 2u,
             "boot-arg gating lets only ==1 and '-' rows through");
    CheckEqU(gFake.callCount, 2u, "two rows reach union_mount");
    CheckStr(gFake.calls[0].src, "/private/var/ngpu/on", "the enabled boot-arg row mounts first");
    CheckStr(gFake.calls[1].src, "/private/var/ngpu/nogate", "the '-' row mounts without a gate");
    Check(dagu_syshook_get_mount_status("off", &stage, nullptr), "absent boot-arg row is recorded");
    CheckEqI(stage, 0, "absent boot-arg row keeps stage 0");
    Check(dagu_syshook_get_mount_status("zero", &stage, nullptr), "zero-valued boot-arg row recorded");
    CheckContains(gFake.logs, "skipped(boot-arg)", "boot-arg skip is visible in the log");
}

/* ---------------------------------------------------------------------------------------------
 * 8. 失败判定 + HWMonitor 节点契约。 */
static VOID StagesAndMonitor(VOID)
{
    SysHookKernelOps ops;
    UINT64 count = 0u;
    UINT64 failed = 0u;
    INT64 value = 0;
    char dir[4096];

    BeginCase();
    gFake.readRc = 0;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("m.ok", "-", "/private/var/ngpu/ok", "/usr/lib", "/usr/lib/dyld", "/usr/lib/ok",
            "\n");
    TextRow("m.gated", "-", "/private/var/ngpu/gated", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/gated", "\n");
    TextRow("m.mountfail", "-", "/private/var/ngpu/mountfail", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/mountfail", "\n");
    TextRow("m.keeperfail", "-", "/private/var/ngpu/keeperfail", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/keeperfail", "\n");
    gFake.manifest = gText;
    gFake.plans[0].src = "/private/var/ngpu/ok";
    gFake.plans[0].stage = 5;
    gFake.plans[0].status = 0;
    gFake.plans[1].src = "/private/var/ngpu/gated";
    gFake.plans[1].stage = 1; /* 自门控：源目录不存在，不算失败 */
    gFake.plans[1].status = 2;
    gFake.plans[2].src = "/private/var/ngpu/mountfail";
    gFake.plans[2].stage = 3;
    gFake.plans[2].status = -22;
    gFake.plans[3].src = "/private/var/ngpu/keeperfail";
    gFake.plans[3].stage = 4;
    gFake.plans[3].status = -5;
    gFake.planCount = 4;
    /* DETAIL 节点只有在 group 掩码打开时才收值（publish 是被掩码 gate 的），所以先抬掩码，
     * 这对应"运维把 hook 组开到 ALL 之后重启/重跑"的真实用法。默认掩码下的行为在下面单独覆盖。 */
    Check(hw_mon_set_mask("hook", HW_MON_LVL_ALL), "the hook group mask can be raised to all");

    ops = FakeOpsTable();
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 4u,
             "four manifest rows are attempted");

    /* stage 3/4 = 失败；stage 1 = 自门控，不算失败。 */
    Check(hw_mon_read_u64_force("hook.failed", &failed), "hook.failed is readable");
    CheckEqU((UINTN)failed, 2u, "hook.failed counts stage!=5 && stage!=1");
    Check(hw_mon_read_u64_force("hook.count", &count), "hook.count is readable");
    CheckEqU((UINTN)count, 4u, "hook.count counts every attempted row");
    CheckContains(gFake.logs, "[syshook] mode=manifest total=4 failed=2",
                  "per-entry failures reach the summary line");

    Check(hw_mon_read_i64("hook.m.ok.stage", &value), "hook.m.ok.stage reads with the mask open");
    CheckEqI((INT32)value, 5, "hook.m.ok.stage holds stage 5");
    Check(hw_mon_read_i64("hook.m.mountfail.status", &value), "status node reads");
    CheckEqI((INT32)value, -22, "status node holds the negative errno");
    Check(hw_mon_read_i64("hook.m.keeperfail.stage", &value), "keeper-failure stage node reads");
    CheckEqI((INT32)value, 4, "keeper-failure stage is 4");

    /* 节点目录契约：path/group/unit/kind/perms/level/enabled。 */
    const UINTN dirLen = hw_mon_list("hook.", dir, sizeof(dir));
    Check(dirLen != 0u, "the monitor lists the hook nodes");
    CheckContains(dir, "hook.count\thook\t\tu64\tr\t1\t1\n",
                  "hook.count is group hook, unit empty, u64, read-only, BASIC, enabled");
    CheckContains(dir, "hook.failed\thook\t\tu64\tr\t1\t1\n",
                  "hook.failed carries the same contract as hook.count");
    CheckContains(dir, "hook.m.ok.stage\thook\t\ti64\tr\t2\t1\n",
                  "hook.m.ok.stage is i64 DETAIL (now enabled)");
    CheckContains(dir, "hook.m.ok.status\thook\t\ti64\tr\t2\t1\n",
                  "hook.m.ok.status is i64 DETAIL");

    /* 路径长度：最长的合法 name（31 B）也必须装进 HW_MON_MAX_PATH(48)。 */
    {
        CHAR8 longName[SYSHOOK_MAX_NAME];
        std::memset(longName, 'n', sizeof(longName));
        longName[31] = '\0';
        BeginCase();
        gFake.readRc = 0;
        TextReset();
        TextAdd("# SYSHOOK-MANIFEST v1\n");
        TextRow(longName, "-", "/private/var/ngpu/x", "/usr/lib", "/usr/lib/dyld", "/usr/lib/x",
                "\n");
        gFake.manifest = gText;
        Check(hw_mon_set_mask("hook", HW_MON_LVL_ALL), "mask raise for the long-name case");
        ops = FakeOpsTable();
        (VOID)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops);
        CHAR8 path[64];
        std::snprintf(path, sizeof(path), "hook.%s.status", longName);
        Check(std::strlen(path) < 48u, "the longest hook path stays below HW_MON_MAX_PATH");
        Check(hw_mon_node_count() >= 4u, "the long-name nodes are registered");
        Check(hw_mon_read_i64(path, &value), "the longest node path registers and reads");
    }

    /* union_mount 回调缺失：计入 attempted + failed，不崩。 */
    BeginCase();
    gFake.readRc = -2;
    gFake.useUnionMount = FALSE;
    EnableAddonArgs();
    ops = FakeOpsTable();
    ops.union_mount = nullptr;
    CheckEqU((UINTN)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops), 6u,
             "a missing union_mount callback still counts the attempts");
    Check(hw_mon_read_u64_force("hook.failed", &failed), "hook.failed readable without union_mount");
    CheckEqU((UINTN)failed, 6u, "a missing union_mount callback counts every row as failed");

    /* DETAIL 节点默认掩码下不发布：这是"默认只多 2 槽、零负担"的契约本身。 */
    BeginCase();
    gFake.readRc = 0;
    TextReset();
    TextAdd("# SYSHOOK-MANIFEST v1\n");
    TextRow("masked", "-", "/private/var/ngpu/masked", "/usr/lib", "/usr/lib/dyld",
            "/usr/lib/masked", "\n");
    gFake.manifest = gText;
    ops = FakeOpsTable();
    (VOID)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops);
    Check(!hw_mon_read_i64("hook.masked.stage", &value),
          "hook.<name>.stage stays unreadable while the DETAIL mask is off");
    Check(hw_mon_read_u64_force("hook.count", &count),
          "hook.count (BASIC) is readable with the default mask");
}

/* ---------------------------------------------------------------------------------------------
 * 9. 状态查询边界 + 复位。 */
static VOID StatusQueries(VOID)
{
    SysHookKernelOps ops;
    INT32 stage = 77;
    INT32 status = 77;

    BeginCase();
    EnableAddonArgs();
    ops = FakeOpsTable();
    (VOID)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops);

    Check(dagu_syshook_get_mount_status("audio.hal", &stage, &status), "known name is found");
    CheckEqI(stage, 5, "known name reports stage 5");
    CheckEqI(status, 0, "known name reports status 0");
    Check(dagu_syshook_get_mount_status("audio.hal", nullptr, nullptr),
          "null out parameters are allowed");
    Check(!dagu_syshook_get_mount_status("nope", &stage, &status), "unknown name returns FALSE");
    CheckEqI(stage, 0, "unknown name zeroes *out_stage");
    CheckEqI(status, 0, "unknown name zeroes *out_status");
    Check(!dagu_syshook_get_mount_status(nullptr, &stage, &status), "null name returns FALSE");

    CheckEqU(SysHookMountRecordCount(), 6u, "six records are kept for the console");
    {
        const CHAR8 *name = nullptr;
        BOOL skipped = TRUE;
        INT32 recordStage = 0;
        INT32 recordStatus = 0;
        Check(SysHookMountRecordAt(0, &name, &recordStage, &recordStatus, &skipped),
              "record 0 is readable");
        CheckStr(name, "audio.hal", "record 0 is the audio HAL row");
        Check(!skipped, "record 0 is not skipped");
        CheckEqI(recordStage, 5, "record 0 stage is 5");
        Check(!SysHookMountRecordAt(99, &name, &recordStage, &recordStatus, &skipped),
              "out-of-range record index returns FALSE");
        Check(SysHookMountRecordAt(0, nullptr, nullptr, nullptr, nullptr),
              "null record out parameters are allowed");
    }

    dagu_syshook_reset_for_test();
    CheckEqU(SysHookMountRecordCount(), 0u, "reset clears the record table");
    CheckStr(SysHookMountMode(), "none", "reset restores mode=none");
    Check(!dagu_syshook_get_mount_status("audio.hal", &stage, &status),
          "reset makes old names unknown again");
}

/* ---------------------------------------------------------------------------------------------
 * 10. sandbox / Metal 契约：16 字符窗口守卫。 */

static BOOL IsFullBundleId(const CHAR8 *item)
{
    /* 17 B 的完整 bundle id：只有下面前缀确认过的那些允许超过 16 字节。 */
    static const CHAR8 *const kAllowed[] = { "com.apple.WebKit" };
    for (UINTN i = 0; i < sizeof(kAllowed) / sizeof(kAllowed[0]); i++) {
        if (std::strcmp(item, kAllowed[i]) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static VOID CheckSandboxRole(SysHookSandboxRole role, const CHAR8 *expected, const CHAR8 *what)
{
    const CHAR8 *clients = dagu_syshook_sandbox_clients(role);
    CHAR8 items[48][24];
    UINTN itemCount = 0u;
    UINTN pos = 0u;
    BOOL fitsWindow = TRUE;
    BOOL noEmptyItem = TRUE;
    BOOL unique = TRUE;
    BOOL noWindowCollision = TRUE;

    Check(clients != nullptr, what);
    CheckStr(clients, expected, what);
    if (clients == nullptr) {
        return;
    }
    const UINTN len = SysHookStrLen(clients);
    Check(len > 0u, "sandbox string is non-empty");
    Check(std::strpbrk(clients, " \t\r\n") == nullptr,
          "sandbox string contains no whitespace at all (the grant parser only splits on ',')");
    Check(clients[0] != ',' && clients[len - 1u] != ',',
          "sandbox string has no comma at either end");

    while (pos < len && itemCount < 48u) {
        UINTN start = pos;
        UINTN end;

        while (pos < len && clients[pos] != ',') {
            pos++;
        }
        end = pos;
        if (pos < len) {
            pos++;
        }
        const UINTN itemLen = end - start;
        if (itemLen == 0u || itemLen + 1u > sizeof(items[0])) {
            noEmptyItem = FALSE;
            continue;
        }
        std::memcpy(items[itemCount], clients + start, itemLen);
        items[itemCount][itemLen] = '\0';
        if (itemLen > 16u && !IsFullBundleId(items[itemCount])) {
            fitsWindow = FALSE;
            std::printf("  sandbox item too long for the 16-byte window: \"%s\" (%u)\n",
                        items[itemCount], (unsigned)itemLen);
        }
        itemCount++;
    }
    Check(itemCount >= 1u, "sandbox string has at least one item");
    Check(noEmptyItem, "sandbox string has no empty item (no ',,', no trailing ',')");
    Check(fitsWindow,
          "every sandbox item fits proc_selfname()'s 16-character window (full bundle ids allowed)");

    for (UINTN i = 0; i < itemCount; i++) {
        for (UINTN j = i + 1u; j < itemCount; j++) {
            if (std::strcmp(items[i], items[j]) == 0) {
                unique = FALSE;
            }
            /* 比较实现只看 min(L,16) 字节：两个不同项若共享 16 字节前缀，白名单就分不开它们。 */
            if (std::strncmp(items[i], items[j], 16u) == 0) {
                noWindowCollision = FALSE;
            }
        }
    }
    Check(unique, "sandbox items are unique");
    Check(noWindowCollision, "no two sandbox items collide inside the 16-byte comparison window");
}

static VOID SandboxContract(VOID)
{
    const CHAR8 *gpu = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_GPU);
    const CHAR8 *video = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_VIDEO);
    const CHAR8 *sensors = dagu_syshook_sandbox_clients(SYSHOOK_ROLE_SENSORS);

    /* 与 SysHookProfileIpados17.cpp 逐字节相同的黄金串（含 SharingUIService，共 35 项）。 */
    static const CHAR8 kGpuGolden[] =
        "backboardd,SpringBoard,MobileSafari,com.apple.WebKit,InputUI,MobileSlideShow,"
        "Preferences,iconservicesagen,PosterBoard,PridePosterExten,CollectionsPoste,"
        "AegirPoster,KaleidoscopePost,PhotosPosterProv,UnityPosterExten,GradientPosterEx,"
        "EmojiPosterExten,WidgetRenderer_D,MTLCompilerServi,chronod,"
        "PhotosUIService,Spotlight,MobileNotes,MobileTimer,MobileCal,Weather,Files,Maps,"
        "Books,Music,Tips,Reminders,Contacts,Shortcuts,SharingUIService";

    CheckStr(gpu, kGpuGolden, "GPU sandbox string equals the AGXAccelerator.cpp golden copy");
    CheckStr(dagu_syshook_sandbox_clients(SYSHOOK_ROLE_BACKLIGHT), "backboardd",
             "backlight role is backboardd (DaguBacklight.cpp:327)");
    CheckStr(dagu_syshook_sandbox_clients(SYSHOOK_ROLE_AUDIO), "audiomxd,mediaserverd",
             "audio role is audiomxd,mediaserverd (DaguAudioService.cpp:490)");
    Check(video == nullptr, "video role has no sandbox grant on iPadOS 17");
    Check(sensors == nullptr, "sensors role has no sandbox grant on iPadOS 17");
    Check(dagu_syshook_sandbox_clients((SysHookSandboxRole)SYSHOOK_ROLE_COUNT) == nullptr,
          "role == COUNT returns NULL");
    /* 6 是枚举可表示但不在 SYSHOOK_ROLE_COUNT 内的值（用 99 会先触发 enum 载入 UB）。 */
    Check(dagu_syshook_sandbox_clients((SysHookSandboxRole)6) == nullptr,
          "an unassigned role value returns NULL");

    CheckStr(dagu_syshook_gpu_metal_plugin_name(), "NativeAdrenoMetal",
             "MetalPluginName matches AGXAccelerator.cpp");
    CheckStr(dagu_syshook_gpu_metal_plugin_class(), "NativeAdrenoMetalDevice",
             "MetalPluginClassName matches AGXAccelerator.cpp");

    CheckSandboxRole(SYSHOOK_ROLE_GPU, kGpuGolden, "GPU role contract");
    CheckSandboxRole(SYSHOOK_ROLE_BACKLIGHT, "backboardd", "backlight role contract");
    CheckSandboxRole(SYSHOOK_ROLE_AUDIO, "audiomxd,mediaserverd", "audio role contract");

    /* 条目数与内容：35 项（原 34 项 + SharingUIService）。 */
    {
        UINTN count = 0u;
        for (UINTN i = 0u; gpu[i] != '\0'; i++) {
            if (gpu[i] == ',') {
                count++;
            }
        }
        CheckEqU(count + 1u, 35u, "the GPU whitelist has exactly 35 entries");
        CheckContains(gpu, ",SharingUIService", "SharingUIService is granted AGXDeviceUserClient for ShareSheet");
        CheckContains(gpu, "iconservicesagen,", "16-char truncated iconservicesagent is preserved");
        CheckContains(gpu, "CollectionsPoste,", "16-char truncated CollectionsPoster is preserved");
        CheckContains(gpu, "PridePosterExten,", "16-char truncated PridePosterExtension preserved");
        CheckContains(gpu, "PhotosPosterProv,", "16-char truncated PhotosPosterProvider preserved");
        CheckContains(gpu, "WidgetRenderer_D,", "16-char truncated WidgetRenderer_Default kept");
        CheckContains(gpu, "MTLCompilerServi,", "16-char truncated MTLCompilerService kept");
        CheckContains(gpu, "com.apple.WebKit,", "the full 17-byte bundle id is preserved");
    }
}

/* ---------------------------------------------------------------------------------------------
 * 11. 控制台命令族。 */
static VOID ConsoleCommands(VOID)
{
    SysHookKernelOps ops;
    CHAR8 out[4096];
    CHAR8 tiny[8];

    BeginCase();
    EnableAddonArgs();
    ops = FakeOpsTable();
    (VOID)dagu_syshook_mount_all(kFakeProc, kFakeScratch, &ops);

    Check(!dagu_syshook_handle_command("hwmon.list", out, sizeof(out)),
          "hwmon.* is not claimed by syshook");
    Check(!dagu_syshook_handle_command("syshook", out, sizeof(out)),
          "'syshook' without the dot is not claimed");
    Check(!dagu_syshook_handle_command("syshooks.status", out, sizeof(out)),
          "a lookalike prefix is not claimed");
    Check(!dagu_syshook_handle_command(nullptr, out, sizeof(out)), "null command is refused");
    Check(!dagu_syshook_handle_command("syshook.status", nullptr, sizeof(out)),
          "null output buffer is refused");
    Check(!dagu_syshook_handle_command("syshook.status", out, 0u), "zero capacity is refused");

    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.status", out, sizeof(out)), "syshook.status is claimed");
    CheckContains(out, "[syshook] mode=builtin", "status prints the mount mode");
    CheckContains(out, "records=6", "status prints the record count");
    CheckContains(out, "failed=0", "status prints the failure count");
    CheckContains(out, "audio.hal stage=5 status=0", "status prints each row's stage/status");
    CheckContains(out, "\r\n", "status lines end with CRLF for the USB console");

    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.sandbox", out, sizeof(out)),
          "syshook.sandbox is claimed");
    CheckContains(out, "gpu=backboardd,SpringBoard", "sandbox prints the GPU whitelist");
    CheckContains(out, "backlight=backboardd", "sandbox prints the backlight role");
    CheckContains(out, "video=-", "sandbox prints '-' for a role with no grant");
    CheckContains(out, "gpu=", "sandbox prints the GPU role label");
    CheckContains(out, "backboardd", "sandbox prints backboardd");
    CheckContains(out, "SharingUIService", "sandbox prints the last GPU client (list not truncated)");
    CheckContains(out, "backlight=backboardd", "sandbox prints the backlight role on its own line");
    CheckContains(out, "audio=audiomxd,mediaserverd", "sandbox prints the audio role");
    {
        /* 折行门禁：USB CDC 控制台会丢掉超长整行（实机 gpu= 一行 ~480 B 不显示），
         * 所以每一行都必须 <= 100 字节。 */
        UINTN lineLen = 0u;
        UINTN i = 0u;
        BOOL tooLong = FALSE;

        for (i = 0u; out[i] != '\0'; i++) {
            if (out[i] == '\r') {
                continue;
            }
            if (out[i] == '\n') {
                if (lineLen > 100u) {
                    tooLong = TRUE;
                }
                lineLen = 0u;
                continue;
            }
            lineLen++;
        }
        if (lineLen > 100u) {
            tooLong = TRUE;
        }
        Check(!tooLong, "sandbox keeps every line <= 100 bytes for the USB CDC console");
    }

    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.help", out, sizeof(out)), "syshook.help is claimed");
    CheckContains(out, "syshook.status | syshook.sandbox | syshook.help", "help prints the usage");

    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.bogus", out, sizeof(out)),
          "an unknown syshook subcommand is still claimed");
    CheckContains(out, "unknown subcommand", "an unknown subcommand prints usage");

    /* 命令带行尾/参数：token 之后的内容不该影响匹配。 */
    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.status \r\n", out, sizeof(out)),
          "trailing whitespace after the token is tolerated");
    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.sandbox extra", out, sizeof(out)),
          "a trailing argument is tolerated");

    /* 小缓冲：写多少算多少，但必须 NUL 结尾（ASan 会抓越界）。 */
    std::memset(tiny, 0x7F, sizeof(tiny));
    Check(dagu_syshook_handle_command("syshook.status", tiny, sizeof(tiny)),
          "a tiny output buffer is still claimed");
    Check(tiny[sizeof(tiny) - 1u] == '\0', "a tiny output buffer is still NUL terminated");

    /* 复位后 status 如实反映空表。 */
    dagu_syshook_reset_for_test();
    out[0] = '\0';
    Check(dagu_syshook_handle_command("syshook.status", out, sizeof(out)),
          "status works before any mount ran");
    CheckContains(out, "records=0", "status reports an empty table before mount");
    CheckContains(out, "mode=none", "status reports mode=none before mount");
}

/* ---------------------------------------------------------------------------------------------
 * 12. 常量契约（与 §3.2 冻结 ABI 逐项一致）。 */
static VOID AbiConstants(VOID)
{
    CheckEqU(SYSHOOK_MAX_MOUNTS, 24u, "SYSHOOK_MAX_MOUNTS is 24");
    CheckEqU(SYSHOOK_MAX_NAME, 32u, "SYSHOOK_MAX_NAME is 32");
    CheckEqU(SYSHOOK_MAX_PATH, 160u, "SYSHOOK_MAX_PATH is 160");
    CheckEqU(SYSHOOK_MAX_POINT, 224u, "SYSHOOK_MAX_POINT is 224");
    CheckEqU(SYSHOOK_MANIFEST_MAX, 8192u, "SYSHOOK_MANIFEST_MAX is 8192");
    CheckStr(SYSHOOK_MANIFEST_PATH, "/private/var/ngpu/hooks.manifest",
             "SYSHOOK_MANIFEST_PATH is the fixed Data path");
    CheckEqU((UINTN)SYSHOOK_ROLE_GPU, 0u, "SYSHOOK_ROLE_GPU is 0");
    CheckEqU((UINTN)SYSHOOK_ROLE_BACKLIGHT, 1u, "SYSHOOK_ROLE_BACKLIGHT is 1");
    CheckEqU((UINTN)SYSHOOK_ROLE_AUDIO, 2u, "SYSHOOK_ROLE_AUDIO is 2");
    CheckEqU((UINTN)SYSHOOK_ROLE_VIDEO, 3u, "SYSHOOK_ROLE_VIDEO is 3");
    CheckEqU((UINTN)SYSHOOK_ROLE_SENSORS, 4u, "SYSHOOK_ROLE_SENSORS is 4");
    CheckEqU((UINTN)SYSHOOK_ROLE_COUNT, 5u, "SYSHOOK_ROLE_COUNT is 5");

    /* 内置表本身（不经挂载路径）：name/boot_arg/src/target/keeper/probe 全字段黄金比对。 */
    const SysHookProfile *profile = SysHookProfileActive();
    Check(profile != nullptr, "an OS profile is compiled in");
    if (profile != nullptr) {
        CheckStr(profile->id, "ipados-17.7.11-21H461", "the iPadOS 17 profile is active");
        CheckEqU(profile->mount_count, 6u, "the builtin table has six rows");
        Check(profile->mounts != nullptr, "the builtin table is present");
        if (profile->mounts != nullptr) {
            for (UINTN i = 0; i < 6u; i++) {
                CheckStr(profile->mounts[i].name, kGoldenRows[i].name, "builtin name golden");
                CheckStr(profile->mounts[i].boot_arg, kGoldenRows[i].bootArg,
                         "builtin boot_arg golden");
                CheckStr(profile->mounts[i].src, kGoldenRows[i].src, "builtin src golden");
                CheckStr(profile->mounts[i].target, kGoldenRows[i].target, "builtin target golden");
                CheckStr(profile->mounts[i].keeper, kGoldenRows[i].keeper, "builtin keeper golden");
                CheckStr(profile->mounts[i].probe, kGoldenRows[i].probe, "builtin probe golden");
            }
        }
    }
}

int main()
{
    ManifestValid();
    ManifestHostile();
    SkipListSemantics();
    BuiltinFallback();
    DisabledGate();
    SkipGate();
    BootArgGate();
    StagesAndMonitor();
    StatusQueries();
    SandboxContract();
    ConsoleCommands();
    AbiConstants();

    std::printf("test_syshook: %u checks, %u failures\n", (unsigned)gChecks, (unsigned)gFailures);
    return gFailures == 0u ? 0 : 1;
}
