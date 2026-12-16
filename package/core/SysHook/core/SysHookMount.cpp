/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookMount.cpp —— 开机预 launchd 的 Hook 挂载循环（package/core/SysHook/core）。
 *
 * 这是 Phase 1 替代 4 条 `dagu-*-mount.patch` 的那一半"表/清单驱动"逻辑。内核侧只剩一个
 * 固定薄钩子（kern_exec.c 里 ~45 行）弱调用 `dagu_syshook_mount_all()`，把
 * `SysHookKernelOps` 递进来；本文件负责：
 *
 *   1. 判断全局闸：`syshook=0` 一律不挂（记录模式 "disabled"）；
 *   2. 取清单 `/private/var/ngpu/hooks.manifest`：
 *        - 读到且魔数合法      → 用清单条目（模式 "manifest"）；
 *        - 读不到 / 没有回调    → 回退编译进 Profile 的内置 6 条硬表（模式 "builtin"）；
 *        - 读到但魔数非法/空表 → 记 WARN，**仍然回退内置表**（安全优先：宁可少新 Hook，不可砖机）；
 *   3. 逐条应急闸：`syshook-skip=<name1,name2>` 精确匹配跳过；
 *   4. 逐条开机闸：清单行的 `boot_arg` 非 "-" 时，仍要求该 boot arg 存在且 == 1；
 *   5. 调 `ops->union_mount()`（长度**含结尾 NUL**，与 patch 里的 sizeof 一致），
 *      stage==1（源缺失自门控）与 stage==5（probe 可见）视为非失败，其余计入 failed；
 *   6. 每条立即发布 `hook.<name>.stage` / `hook.<name>.status` 到 HWMonitor，
 *      并发布汇总 `hook.count` / `hook.failed`；`hw_mon_init()` 在 bsd_init.c 里严格早于
 *      `load_init_program()`，所以这里不需要延迟暂存队列。
 *
 * 状态全部是 .bss 定长数组：本归档被 `-force_load`，任何静态构造器都会在内核表还不存在时
 * 运行，`scripts/dagu/dagu-syshook.py` 因此把 0 `__mod_init_func` 槽当硬门禁。
 */
#include "SysHook.h"
#include "core/SysHookManifest.h"
#include "profiles/SysHookProfile.h"
#include "hwmonitor/HWMonitor.h"

namespace {

/* 一条挂载的最终结果。`reached` 表示真的调过 union_mount（"尝试过的条数"用它计数），
 * `skipped` 表示被应急闸/开机闸挡下（stage/status 保持 0，与失败区分开）。 */
struct SysHookMountRecord {
    CHAR8 name[SYSHOOK_MAX_NAME];
    INT32 stage;
    INT32 status;
    BOOL skipped;
    BOOL reached;
};

const CHAR8 kGroupHook[] = "hook";
const UINT32 kStageSuccess = 5u;   /* probe 可见 = 挂载成功 */
const UINT32 kStageSelfGated = 1u; /* 源目录不存在 = native_gpu_addon_mount 的自门控，非失败 */

SysHookMountRecord gRecords[SYSHOOK_MAX_MOUNTS];
UINTN gRecordCount;
CHAR8 gMode[SYSHOOK_MODE_MAX] = "none";
CHAR8 gSkipList[SYSHOOK_MAX_PATH];
/* read_file 交回来的原始清单 + 解析出来的 24 格条目：全部 .bss，零堆。 */
CHAR8 gManifest[SYSHOOK_MANIFEST_MAX];
SysHookManifestEntry gEntries[SYSHOOK_MAX_MOUNTS];
/* HWMonitor 句柄缓存。注册按 path 幂等，缓存只是省掉重复的字符串比较。 */
HwMonHandle gCountHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gFailedHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gStageHandle[SYSHOOK_MAX_MOUNTS];
HwMonHandle gStatusHandle[SYSHOOK_MAX_MOUNTS];

/* `hook.` + name(≤31) + `.status`(7) = 43 B，必须装得进 HW_MON_MAX_PATH(48, HwMonRegistry.h)。
 * 这条断言把"以后有人放宽 SYSHOOK_MAX_NAME"变成编译失败，而不是运行时静默丢节点。 */
static_assert(5u + (SYSHOOK_MAX_NAME - 1u) + 7u <= 48u,
              "hook.<name>.status must fit HW_MON_MAX_PATH (48 bytes)");

VOID ResetState(VOID)
{
    UINTN i;

    SysHookZero(gRecords, sizeof(gRecords));
    gRecordCount = 0u;
    SysHookZero(gSkipList, sizeof(gSkipList));
    SysHookZero(gManifest, sizeof(gManifest));
    SysHookZero(gEntries, sizeof(gEntries));
    SysHookZero(gStageHandle, sizeof(gStageHandle));
    SysHookZero(gStatusHandle, sizeof(gStatusHandle));
    gCountHandle = HW_MON_INVALID_HANDLE;
    gFailedHandle = HW_MON_INVALID_HANDLE;
    SysHookZero(gMode, sizeof(gMode));
    (VOID)SysHookStore(gMode, sizeof(gMode), "none", 4u);
    for (i = 0u; i < SYSHOOK_MAX_MOUNTS; i++) {
        gStageHandle[i] = HW_MON_INVALID_HANDLE;
        gStatusHandle[i] = HW_MON_INVALID_HANDLE;
    }
}

VOID SetMode(const CHAR8 *mode)
{
    SysHookZero(gMode, sizeof(gMode));
    (VOID)SysHookStore(gMode, sizeof(gMode), mode, SysHookStrLen(mode));
}

VOID Log(const SysHookKernelOps *ops, const CHAR8 *line)
{
    if (ops != (const SysHookKernelOps *)0 && ops->log_line != (VOID (*)(const CHAR8 *))0) {
        ops->log_line(line);
    }
}

/* 拼 "[syshook] <head><value>" 这类一行日志（值必须自己已经格式化好）。 */
VOID LogPair(const SysHookKernelOps *ops, const CHAR8 *head, UINT64 value)
{
    CHAR8 line[SYSHOOK_MAX_PATH];
    UINTN pos = 0u;

    SysHookZero(line, sizeof(line));
    (VOID)SysHookAppendStr(line, sizeof(line), &pos, head);
    (VOID)SysHookAppendU64(line, sizeof(line), &pos, value);
    Log(ops, line);
}

/* 单条挂载结果行。`suffix` 为 NULL 表示正常（挂过）；否则是 " skipped(skip-list)" /
 * " skipped(boot-arg)"，让串口日志一眼看出"没挂"和"挂失败"的区别。 */
VOID LogEntry(const SysHookKernelOps *ops, const CHAR8 *name, INT32 stage, INT32 status,
              const CHAR8 *suffix)
{
    CHAR8 line[SYSHOOK_MAX_PATH];
    UINTN pos = 0u;

    SysHookZero(line, sizeof(line));
    (VOID)SysHookAppendStr(line, sizeof(line), &pos, "[syshook] ");
    (VOID)SysHookAppendStr(line, sizeof(line), &pos, name);
    (VOID)SysHookAppendStr(line, sizeof(line), &pos, " stage=");
    (VOID)SysHookAppendI32(line, sizeof(line), &pos, stage);
    (VOID)SysHookAppendStr(line, sizeof(line), &pos, " status=");
    (VOID)SysHookAppendI32(line, sizeof(line), &pos, status);
    if (suffix != (const CHAR8 *)0) {
        (VOID)SysHookAppendStr(line, sizeof(line), &pos, suffix);
    }
    Log(ops, line);
}

/* HWMonitor 值槽注册：group "hook"，只读，单位空。失败（表满/路径超长）返回非法句柄，
 * 之后的 publish 就是 no-op —— 挂载本身不受影响，这是刻意的：监控坏了不能拖垮开机。 */
HwMonHandle RegisterHookValue(const CHAR8 *path, HwMonKind kind, UINT32 level)
{
    HwMonValueDesc desc = {};

    desc.path = path;
    desc.group = kGroupHook;
    desc.unit = (const CHAR8 *)0;
    desc.kind = kind;
    desc.level = level;
    desc.perms = 0u;
    desc.multi_writer = 0u;
    desc.write_fn = (HwMonWriteFn)0;
    desc.ctx = (VOID *)0;
    return hw_mon_register_value(&desc);
}

VOID PublishSummary(UINTN attempted, UINTN failed)
{
    if (gCountHandle == HW_MON_INVALID_HANDLE) {
        gCountHandle = RegisterHookValue("hook.count", HW_MON_U64, HW_MON_LVL_BASIC);
    }
    if (gFailedHandle == HW_MON_INVALID_HANDLE) {
        gFailedHandle = RegisterHookValue("hook.failed", HW_MON_U64, HW_MON_LVL_BASIC);
    }
    (VOID)hw_mon_publish_u64(gCountHandle, (UINT64)attempted);
    (VOID)hw_mon_publish_u64(gFailedHandle, (UINT64)failed);
}

/* `hook.<name>.stage` / `hook.<name>.status`：DETAIL 级，默认掩码下不占带宽，
 * 开 `hwmon.mask hook 6` 或 `syshook.status` 才看明细。 */
VOID PublishEntry(UINTN index, const CHAR8 *name, INT32 stage, INT32 status)
{
    CHAR8 path[64];
    UINTN pos = 0u;

    if (index >= SYSHOOK_MAX_MOUNTS) {
        return;
    }
    SysHookZero(path, sizeof(path));

    (VOID)SysHookAppendStr(path, sizeof(path), &pos, "hook.");
    (VOID)SysHookAppendStr(path, sizeof(path), &pos, name);
    {
        const UINTN dot = pos;
        (VOID)SysHookAppendStr(path, sizeof(path), &pos, ".stage");
        if (gStageHandle[index] == HW_MON_INVALID_HANDLE) {
            gStageHandle[index] = RegisterHookValue(path, HW_MON_I64, HW_MON_LVL_DETAIL);
        }
        path[dot] = (CHAR8)0;
        pos = dot;
        (VOID)SysHookAppendStr(path, sizeof(path), &pos, ".status");
        if (gStatusHandle[index] == HW_MON_INVALID_HANDLE) {
            gStatusHandle[index] = RegisterHookValue(path, HW_MON_I64, HW_MON_LVL_DETAIL);
        }
    }
    (VOID)hw_mon_publish_i64(gStageHandle[index], (INT64)stage);
    (VOID)hw_mon_publish_i64(gStatusHandle[index], (INT64)status);
}

SysHookMountRecord *AddRecord(const CHAR8 *name)
{
    SysHookMountRecord *record;

    if (gRecordCount >= SYSHOOK_MAX_MOUNTS) {
        return (SysHookMountRecord *)0;
    }
    record = &gRecords[gRecordCount];
    gRecordCount++;
    SysHookZero(record, sizeof(*record));
    (VOID)SysHookStore(record->name, sizeof(record->name), name, SysHookStrLen(name));
    return record;
}

/* `syshook-skip=` 一次性读进 gSkipList；读不到就是空表。 */
VOID LoadSkipList(const SysHookKernelOps *ops)
{
    SysHookZero(gSkipList, sizeof(gSkipList));
    if (ops->boot_arg_str != (BOOL (*)(const CHAR8 *, CHAR8 *, UINTN))0) {
        (VOID)ops->boot_arg_str("syshook-skip", gSkipList, sizeof(gSkipList));
        gSkipList[sizeof(gSkipList) - 1u] = (CHAR8)0;
    }
}

BOOL SkipListed(const CHAR8 *name)
{
    return SysHookListContains(gSkipList, SysHookStrLen(gSkipList), name);
}

/* boot_arg 为 "-" 时无门控；否则沿用旧补丁语义：boot arg 必须存在且值为 1。
 * 回调缺失时视为"不满足"，即跳过该条（安全侧：宁可不挂，不可误挂）。 */
BOOL BootArgAllows(const SysHookKernelOps *ops, const CHAR8 *bootArg)
{
    UINT32 value = 0u;

    if (bootArg[0] == (CHAR8)'-' && bootArg[1] == (CHAR8)0) {
        return TRUE;
    }
    if (ops->boot_arg_u32 == (BOOL (*)(const CHAR8 *, UINT32 *))0) {
        return FALSE;
    }
    if (!ops->boot_arg_u32(bootArg, &value)) {
        return FALSE;
    }
    return value == 1u;
}

/* 取清单。返回 FALSE 表示"用内置硬表"，并且已经打好了原因日志。 */
BOOL LoadManifest(VOID *procCtx, const SysHookKernelOps *ops,
                  const SysHookManifestEntry **outTable, UINTN *outCount)
{
    SysHookManifestInfo info;
    UINTN length = 0u;
    INT32 result;

    *outTable = (const SysHookManifestEntry *)0;
    *outCount = 0u;

    if (ops->read_file == (INT32 (*)(VOID *, const CHAR8 *, CHAR8 *, UINTN, UINTN *))0) {
        Log(ops, "[syshook] manifest: no read_file callback, builtin fallback");
        return FALSE;
    }
    SysHookZero(gManifest, sizeof(gManifest));
    result = ops->read_file(procCtx, SYSHOOK_MANIFEST_PATH, gManifest, sizeof(gManifest), &length);
    if (result != SYSHOOK_EOK) {
        /* -ENOENT 是常态（旧 addon.bin / 尚未跑 compose-hooks.py），不是错误。 */
        LogPair(ops, "[syshook] manifest: read rc=", (UINT64)(-(INT64)result));
        Log(ops, "[syshook] manifest: builtin fallback");
        return FALSE;
    }
    if (length >= sizeof(gManifest)) {
        length = sizeof(gManifest) - 1u; /* read_file 契约是 cap-1，这里再兜一次 */
    }
    if (SysHookManifestParse(gManifest, length, gEntries, SYSHOOK_MAX_MOUNTS, &info) != SYSHOOK_EOK ||
        !info.magic_ok) {
        Log(ops, "[syshook] WARN manifest magic rejected, builtin fallback");
        return FALSE;
    }
    if (info.bad_lines != 0u) {
        LogPair(ops, "[syshook] WARN manifest bad_lines=", (UINT64)info.bad_lines);
    }
    if (info.count == 0u) {
        /* 合法魔数但零条目：更像被截断/写坏，而不是"有意全禁"（那用 syshook=0）。 */
        Log(ops, "[syshook] WARN manifest empty, builtin fallback");
        return FALSE;
    }
    *outTable = gEntries;
    *outCount = info.count;
    return TRUE;
}

}  // namespace

extern "C" INT32 dagu_syshook_mount_all(VOID *proc_ctx, UINT64 scratch,
                                        const SysHookKernelOps *ops)
{
    const SysHookManifestEntry *table;
    UINTN tableCount;
    UINTN attempted = 0u;
    UINTN failed = 0u;
    UINTN i;
    UINT32 hookArg = 1u;

    ResetState();
    if (ops == (const SysHookKernelOps *)0) {
        SetMode("noops");
        return 0;
    }

    /* 纯安全模式：`syshook=0` 让整套 Hook 不挂（排障/砖机回归用），与 4 条 patch 的
     * "boot arg 不存在就不挂"一致 —— 缺席仍然等于 1。 */
    if (ops->boot_arg_u32 != (BOOL (*)(const CHAR8 *, UINT32 *))0 &&
        ops->boot_arg_u32("syshook", &hookArg) && hookArg == 0u) {
        SetMode("disabled");
        PublishSummary(0u, 0u);
        Log(ops, "[syshook] mode=disabled total=0 failed=0");
        return 0;
    }

    LoadSkipList(ops);

    if (LoadManifest(proc_ctx, ops, &table, &tableCount)) {
        SetMode("manifest");
    } else {
        const SysHookProfile *profile = SysHookProfileActive();

        SetMode("builtin");
        table = (profile != (const SysHookProfile *)0) ? profile->mounts
                                                       : (const SysHookManifestEntry *)0;
        tableCount = (profile != (const SysHookProfile *)0) ? profile->mount_count : 0u;
        if (table == (const SysHookManifestEntry *)0) {
            tableCount = 0u;
        }
    }

    for (i = 0u; i < tableCount; i++) {
        const SysHookManifestEntry *entry = &table[i];
        SysHookMountRecord *record = AddRecord(entry->name);
        const CHAR8 *suffix = (const CHAR8 *)0;
        INT32 stage = 0;
        INT32 status = 0;
        BOOL skipped = FALSE;

        if (SkipListed(entry->name)) {
            skipped = TRUE;
            suffix = " skipped(skip-list)";
        } else if (!BootArgAllows(ops, entry->boot_arg)) {
            skipped = TRUE;
            suffix = " skipped(boot-arg)";
        }

        if (!skipped) {
            if (ops->union_mount != (VOID (*)(VOID *, UINT64, const CHAR8 *, UINTN, const CHAR8 *,
                                              UINTN, const CHAR8 *, const CHAR8 *, INT32 *,
                                              INT32 *))0) {
                /* 长度含结尾 NUL：与 patch 里 `sizeof(source)` 完全等价，内核侧按此做边界防御。 */
                ops->union_mount(proc_ctx, scratch,
                                 entry->src, SysHookStrLen(entry->src) + 1u,
                                 entry->target, SysHookStrLen(entry->target) + 1u,
                                 entry->keeper, entry->probe, &stage, &status);
            } else {
                stage = 0;
                status = SYSHOOK_EINVAL;
            }
            attempted++;
            /* stage 1 = 源目录不存在，native_gpu_addon_mount 自己跳过（一条 Hook 的 addon 没带），
             * 这是正常状态而不是失败；stage 5 = probe 可见。其余都算失败。 */
            if ((UINT32)stage != kStageSuccess && (UINT32)stage != kStageSelfGated) {
                failed++;
            }
        }

        if (record != (SysHookMountRecord *)0) {
            record->stage = stage;
            record->status = status;
            record->skipped = skipped;
            record->reached = !skipped;
        }
        PublishEntry(i, entry->name, stage, status);
        LogEntry(ops, entry->name, stage, status, suffix);
    }

    PublishSummary(attempted, failed);
    {
        CHAR8 line[SYSHOOK_MAX_PATH];
        UINTN pos = 0u;

        SysHookZero(line, sizeof(line));
        (VOID)SysHookAppendStr(line, sizeof(line), &pos, "[syshook] mode=");
        (VOID)SysHookAppendStr(line, sizeof(line), &pos, gMode);
        (VOID)SysHookAppendStr(line, sizeof(line), &pos, " total=");
        (VOID)SysHookAppendU64(line, sizeof(line), &pos, (UINT64)attempted);
        (VOID)SysHookAppendStr(line, sizeof(line), &pos, " failed=");
        (VOID)SysHookAppendU64(line, sizeof(line), &pos, (UINT64)failed);
        Log(ops, line);
    }
    return (INT32)attempted;
}

extern "C" BOOL dagu_syshook_get_mount_status(const CHAR8 *name,
                                              INT32 *out_stage, INT32 *out_status)
{
    UINTN i;

    if (out_stage != (INT32 *)0) {
        *out_stage = 0;
    }
    if (out_status != (INT32 *)0) {
        *out_status = 0;
    }
    if (name == (const CHAR8 *)0) {
        return FALSE;
    }
    for (i = 0u; i < gRecordCount; i++) {
        if (SysHookStrEq(gRecords[i].name, name)) {
            if (out_stage != (INT32 *)0) {
                *out_stage = gRecords[i].stage;
            }
            if (out_status != (INT32 *)0) {
                *out_status = gRecords[i].status;
            }
            return TRUE;
        }
    }
    return FALSE;
}

extern "C" UINTN SysHookMountRecordCount(VOID)
{
    return gRecordCount;
}

extern "C" const CHAR8 *SysHookMountMode(VOID)
{
    return gMode;
}

extern "C" BOOL SysHookMountRecordAt(UINTN index, const CHAR8 **out_name,
                                     INT32 *out_stage, INT32 *out_status, BOOL *out_skipped)
{
    if (index >= gRecordCount) {
        return FALSE;
    }
    if (out_name != (const CHAR8 **)0) {
        *out_name = gRecords[index].name;
    }
    if (out_stage != (INT32 *)0) {
        *out_stage = gRecords[index].stage;
    }
    if (out_status != (INT32 *)0) {
        *out_status = gRecords[index].status;
    }
    if (out_skipped != (BOOL *)0) {
        *out_skipped = gRecords[index].skipped;
    }
    return TRUE;
}

#if defined(DAGU_SYSHOOK_HOST_TEST)
extern "C" VOID dagu_syshook_reset_for_test(VOID)
{
    ResetState();
}
#endif
