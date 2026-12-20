/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SysHookProfileIpados17.cpp —— iPadOS 17.7.11 (21H461) 策略表（package/core/SysHook/profiles）。
 *
 * 本文件是**唯一**允许出现 iPadOS 进程名/Metal 插件名/内置挂载表的地方。之前这些值散在：
 *   - package/drivers/Adreno650/services/AGXAccelerator.cpp:84-90   （39 项沙箱白名单，逐字节）
 *   - package/drivers/Adreno650/services/A650Publish.cpp:1539-1544  （同一份串又抄了一遍）
 *   - package/Backlight/DaguBacklight.cpp:327               （"backboardd"）
 *   - package/drivers/Audio/hal/DaguAudioService.cpp:490      （"audiomxd,mediaserverd"）
 * 驱动侧改成 `dagu_syshook_sandbox_clients(SYSHOOK_ROLE_*)` 之后，这四处的字面量就有了唯一
 * 真源；换 OS 只加一个 profile TU（如 macOS 骨架）。
 *
 * 关于 16 字符截断（`iokit/Kernel/IOUserClient.cpp:4341-4364` 的匹配实现）：
 *   `strncmp(name, at, min(L,16)) == 0 && (L >= 16 || name[L] == 0)`，比较对象是
 *   `proc_selfname()` 的 `p->p_name[0..15]`。因此白名单里这些是**故意的 16 字符截断名**
 *   （后面注释是全名），第 17 个字符根本不参与比较，写长只会让人误以为更精确：
 *     iconservicesagen  = iconservicesagent
 *     CollectionsPoste  = CollectionsPoster
 *     PridePosterExten  = PridePosterExtension
 *     PhotosPosterProv  = PhotosPosterProvider
 *     UnityPosterExten  = UnityPosterExtension
 *     GradientPosterEx  = GradientPosterExtension
 *     EmojiPosterExten  = EmojiPosterExtension
 *     WidgetRenderer_D  = WidgetRenderer_Default
 *     MTLCompilerServi  = MTLCompilerService
 *     KaleidoscopePost  = KaleidoscopePoster
 *   `com.apple.WebKit` 是**完整 bundle id（17 B）**，其 16 字节前缀 "com.apple.WebK" 才参与
 *   比较；保留全名是为了让人一眼认出它是什么（截断成 16 会与「这是完整 id」的直觉冲突）。
 *   它与那份 39 项串逐字节一致 —— 本表不做任何"顺手改长/改短"。
 *
 * 内置挂载表是 hooks.manifest 不存在时的安全网：6 条 = 今日 4 条 `dagu-*-mount.patch`
 * （audio 1 + lockdown 1 + bt 2 + wifi 2）。字段顺序 name/boot_arg/src/target/keeper/probe。
 */
#include "SysHook.h"
#include "profiles/SysHookProfile.h"

namespace {

/* NativeSandboxGrantProcess：GPU（Metal 前端 + 渲染/壁纸/编译器相关进程）。
 * 基础 34 项 + SharingUIService（ShareSheet 图标合成，16 字节完整匹配，共 35 项）。 */
const CHAR8 gGpuSandboxClients[] =
    "backboardd,SpringBoard,MobileSafari,com.apple.WebKit,InputUI,MobileSlideShow,"
    "Preferences,iconservicesagen,PosterBoard,PridePosterExten,CollectionsPoste,"
    "AegirPoster,KaleidoscopePost,PhotosPosterProv,UnityPosterExten,GradientPosterEx,"
    "EmojiPosterExten,WidgetRenderer_D,MTLCompilerServi,chronod,"
    "PhotosUIService,Spotlight,MobileNotes,MobileTimer,MobileCal,Weather,Files,Maps,"
    "Books,Music,Tips,Reminders,Contacts,Shortcuts,SharingUIService";

/* 背光：backboardd 是唯一 owner（原 DaguBacklight.cpp:327 的硬编码）。 */
const CHAR8 gBacklightSandboxClients[] = "backboardd";

/* 音频：audiomxd 是 HAL 的 owner，mediaserverd 是 CoreAudio 的宿主
 * （原 DaguAudioService.cpp:490 的硬编码）。 */
const CHAR8 gAudioSandboxClients[] = "audiomxd,mediaserverd";

/* 内置挂载硬表 —— 与 4 条 `dagu-*-mount.patch` 等价的 6 条。 */
const SysHookManifestEntry gBuiltinMounts[] = {
    /* packages/patches/dagu-audio-addon-mount.patch：CoreAudio HAL 叠挂，keeper 是原厂
     * BTAudioHALPlugin.driver（证明 sealed 层还在），probe 是 owner 自己的 DaguAudio.driver。 */
    {
        "audio.hal",
        "audio-addon",
        "/private/var/ngpu/audio",
        "/System/Library/Audio/Plug-Ins/HAL",
        "/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver",
        "/System/Library/Audio/Plug-Ins/HAL/DaguAudio.driver/Info.plist",
    },
    /* dagu-lockdown-pairtrust-mount.patch：pairing/信任链用户态，keeper=amfid、probe=lockdownd。 */
    {
        "lockdown",
        "-",
        "/private/var/ngpu/lockdown",
        "/usr/libexec",
        "/usr/libexec/amfid",
        "/usr/libexec/lockdownd",
    },
    /* dagu-bt-addon-mount.patch 第 1 条：QcaBTType0.dylib 落 /usr/lib（keeper 是 dyld）。 */
    {
        "bt.lib",
        "bt-addon",
        "/private/var/ngpu/bt-lib",
        "/usr/lib",
        "/usr/lib/dyld",
        "/usr/lib/QcaBTType0.dylib",
    },
    /* dagu-bt-addon-mount.patch 第 2 条：bluetoothd/BlueTool 落 /usr/sbin（keeper=notifyd）。
     * probe 只用 overlay 独有的 BlueTool：sealed 层本来就有 /usr/sbin/bluetoothd，
     * 拿 bluetoothd 当 probe 会在没挂上时也判"可见"（假阳性）。 */
    {
        "bt.bin",
        "bt-addon",
        "/private/var/ngpu/bt-bin",
        "/usr/sbin",
        "/usr/sbin/notifyd",
        "/usr/sbin/BlueTool",
    },
    /* dagu-wifi-addon-mount.patch 第 1 条：wpa_supplicant 落 /usr/libexec（keeper=cache loader）。 */
    {
        "wifi.bin",
        "wifi-addon",
        "/private/var/ngpu/wifi-bin",
        "/usr/libexec",
        "/usr/libexec/launchd_cache_loader",
        "/usr/libexec/unixnu-wpa_supplicant",
    },
    /* dagu-wifi-addon-mount.patch 第 2 条：launchd.plist 落 /System/Library/xpc。
     * probe 是 launchd.plist（overlay 独有的项），keeper 是 sealed 层的 extensions.plist。
     * 这里刻意不复用 wifi 那条的 keeper=cache loader 经验：xpc 目录下 keeper 必须是本目录可见项。 */
    {
        "wifi.xpc",
        "wifi-addon",
        "/private/var/ngpu/xpc",
        "/System/Library/xpc",
        "/System/Library/xpc/extensions.plist",
        "/System/Library/xpc/launchd.plist",
    },
};

const SysHookProfile gIpados17Profile = {
    "ipados-17.7.11-21H461",
    {
        gGpuSandboxClients,       /* SYSHOOK_ROLE_GPU */
        gBacklightSandboxClients, /* SYSHOOK_ROLE_BACKLIGHT */
        gAudioSandboxClients,     /* SYSHOOK_ROLE_AUDIO */
        (const CHAR8 *)0,         /* SYSHOOK_ROLE_VIDEO：当前无额外放行 */
        (const CHAR8 *)0,         /* SYSHOOK_ROLE_SENSORS：当前无额外放行 */
    },
    "NativeAdrenoMetal",
    "NativeAdrenoMetalDevice",
    gBuiltinMounts,
    sizeof(gBuiltinMounts) / sizeof(gBuiltinMounts[0]),
};

}  // namespace

extern "C" const SysHookProfile *SysHookProfileActive(VOID)
{
    return &gIpados17Profile;
}

extern "C" const CHAR8 *dagu_syshook_sandbox_clients(SysHookSandboxRole role)
{
    const SysHookProfile *profile = SysHookProfileActive();

    if (profile == (const SysHookProfile *)0 || (UINTN)role >= (UINTN)SYSHOOK_ROLE_COUNT) {
        return (const CHAR8 *)0;
    }
    return profile->sandbox_clients[(UINTN)role];
}

extern "C" const CHAR8 *dagu_syshook_gpu_metal_plugin_name(VOID)
{
    const SysHookProfile *profile = SysHookProfileActive();

    return (profile != (const SysHookProfile *)0) ? profile->metal_plugin_name : (const CHAR8 *)0;
}

extern "C" const CHAR8 *dagu_syshook_gpu_metal_plugin_class(VOID)
{
    const SysHookProfile *profile = SysHookProfileActive();

    return (profile != (const SysHookProfile *)0) ? profile->metal_plugin_class : (const CHAR8 *)0;
}
