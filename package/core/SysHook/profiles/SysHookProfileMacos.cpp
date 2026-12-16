/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookProfileMacos.cpp —— macOS 策略表**扩展骨架**（package/core/SysHook/profiles）。
 *
 * 这个 TU **不编进 iPadOS 归档**（`scripts/dagu/dagu-syshook.py` 的 SOURCES 里没有它），
 * 它存在的意义是把"换 OS 要改哪些值"变成一份可编译、可 review 的清单，而不是散落在
 * 各驱动里的口头约定：
 *
 *   1. 沙箱白名单的结构与 iPadOS 完全不同 —— macOS 的图形/音频服务进程名是
 *      WindowServer / coreaudiod / loginwindow 一类，且 `NativeSandboxGrantProcess`
 *      这套属性本身来自 iOS 化的 IOKit 补丁，macOS 上通常**不需要**这么多放行
 *      （多数进程不受 launch constraint 约束）。所以这里保持 NULL 起步，逐项按取证结果加。
 *   2. Metal 插件在 macOS 上是系统自带的 AGX/Metal 驱动栈，不需要 owner 自带插件名；
 *      因此两个属性先留 NULL（调用方语义：NULL = 不要 setProperty，用系统默认）。
 *   3. 挂载表在 macOS 上不适用（无 launchd 前的 sealed SSV union 需求），留空表；
 *      真正的 macOS 支持应该用单独的 `hooks/<os-profile>/` 编排加自己的 manifest。
 *
 * 编译方式（手工验证时）：把本文件加进 SOURCES，并**去掉** SysHookProfileIpados17.cpp，
 * 否则 `SysHookProfileActive` 会有两个定义 —— 这是刻意的"一次只允许一个 profile"约束。
 * 当 macOS 路线上线时，本文件应改名为 SysHookProfileMacos*.cpp 的真实现，并补 host 单测
 * （16 字符窗口在那条路线上不适用，但逗号分隔契约同样适用）。
 */
#include "SysHook.h"
#include "profiles/SysHookProfile.h"

namespace {

const SysHookProfile gMacosProfile = {
    "macos-skeleton",
    {
        (const CHAR8 *)0, /* SYSHOOK_ROLE_GPU：macOS 用系统 Metal 栈，暂不放行 */
        (const CHAR8 *)0, /* SYSHOOK_ROLE_BACKLIGHT */
        (const CHAR8 *)0, /* SYSHOOK_ROLE_AUDIO */
        (const CHAR8 *)0, /* SYSHOOK_ROLE_VIDEO */
        (const CHAR8 *)0, /* SYSHOOK_ROLE_SENSORS */
    },
    (const CHAR8 *)0, /* metal_plugin_name：NULL = 用系统默认，不 setProperty */
    (const CHAR8 *)0, /* metal_plugin_class：同上 */
    (const SysHookManifestEntry *)0, /* mounts：不提供内置表 */
    0u,                              /* mount_count */
};

}  // namespace

/* 刻意**不叫** SysHookProfileActive：iPadOS 归档已经定义了那个符号；真实切换到 macOS 时
 * 把它改名为 SysHookProfileActive 并从归档 SOURCES 里去掉 iPadOS 那个 TU 即可。 */
extern "C" const SysHookProfile *SysHookProfileMacos(VOID)
{
    return &gMacosProfile;
}
