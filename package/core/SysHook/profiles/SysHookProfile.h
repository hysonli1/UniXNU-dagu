/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookProfile.h —— OS Profile 策略表接口（package/core/SysHook/profiles）。
 *
 * 硬件驱动不认识 "backboardd" / "iconservicesagen" / iPadOS 的 39 项沙箱白名单，也不认识
 * "NativeAdrenoMetal"。它们只声明**角色**（`SysHookSandboxRole`），由本表把角色翻译成当前
 * OS 需要的具体字符串；换 OS（iPadOS 17 → iOS 18 → macOS）时只加一个 profile TU，
 * 驱动一行不改。
 *
 * 一个 profile 提供三样东西：
 *   1. `sandbox_clients[role]`：`NativeSandboxGrantProcess` 的逗号分隔串（NULL = 该角色免放行）；
 *   2. `metal_plugin_name/class`：GPU 强耦合的服务发布属性（其它 OS 可能是别的插件名）；
 *   3. `mounts/mount_count`：`hooks.manifest` 不存在时的**内置硬表兜底**（开机安全网）。
 *
 * 表全部是 `const` 静态数据（全常量初始化，因此不产生 `__GLOBAL__sub_I_*` / `__mod_init_func`）。
 * 拿到的是借用指针，生命周期到内核结束；调用方不得释放或写。
 */
#ifndef SYSHOOK_PROFILE_H
#define SYSHOOK_PROFILE_H

#include "types.h"
#include "SysHook.h"
#include "core/SysHookManifest.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SysHookProfile {
    const CHAR8 *id; /* 诊断用，如 "ipados-17.7.11-21H461" */
    /* 每个角色一条 NativeSandboxGrantProcess 串；NULL 表示该角色在当前 OS 无需额外放行。 */
    const CHAR8 *sandbox_clients[SYSHOOK_ROLE_COUNT];
    const CHAR8 *metal_plugin_name;
    const CHAR8 *metal_plugin_class;
    /* 内置挂载硬表：hooks.manifest 读不到 / 魔数非法时用它兜底（与今日 6 条挂载等价）。 */
    const SysHookManifestEntry *mounts;
    UINTN mount_count;
} SysHookProfile;

/* 当前编译进来的 OS Profile。iPadOS 归档里由 SysHookProfileIpados17.cpp 定义；换 OS 时由新的
 * profile TU 定义同名符号（一次只允许一个定义，重复定义会让链接直接失败，这是刻意的）。 */
const SysHookProfile *SysHookProfileActive(VOID);

#ifdef __cplusplus
}
#endif

#endif /* SYSHOOK_PROFILE_H */
