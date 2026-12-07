#include "DebugUtil/DebugUtil.h"
#include <stdarg.h>

#if defined(DEBUGUTIL_HOSTED)
#include <cstdio>
#include <cstdlib>
#else
#include <mach/boolean.h>
#endif

#if !defined(DEBUGUTIL_HOSTED)
extern "C" {
boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);
boolean_t oslog_is_safe(void);
bool      bsd_log_lock(bool safe);
void      bsd_log_unlock(void);
bool      vprintf_log_locked(const char *fmt, va_list ap, bool driverkit);
void      logwakeup(void);
void      kprintf(const char *fmt, ...) DEBUGUTIL_PRINTFLIKE(1, 2);
int       snprintf(char *str, size_t size, const char *fmt, ...) DEBUGUTIL_PRINTFLIKE(3, 4);
int       vsnprintf(char *str, size_t size, const char *fmt, va_list ap);
void      panic(const char *string, ...);

/* 由 patches/xnu/dagu-display-video-physical.patch 在 video_console.c 中定义 */
extern int dagu_video_console_active;
}
#endif

/* ============================================================================
 * 静态元数据表（由 DebugTags.def 自动展开）
 * ============================================================================ */

#define MODULE_TAG(id, name, arg)                                               \
    static const DebugUtil::SubMeta kSubs_##id[] = {
#define MODULE_SUB(sub, name, bit)                                              \
        { (name), static_cast<UINT8>(bit) },
#define MODULE_TAG_END()                                                        \
    };
#include "DebugTags.def"
#undef MODULE_TAG
#undef MODULE_SUB
#undef MODULE_TAG_END

const DebugUtil::ModuleMeta DebugUtil::kModuleTable[MODULE_MAX] = {
#define MODULE_TAG(id, name, arg)                                               \
    { (name), (arg), kSubs_##id,                                                \
      static_cast<UINT32>(sizeof(kSubs_##id) / sizeof(kSubs_##id[0])) },
#define MODULE_SUB(sub, name, bit)
#define MODULE_TAG_END()
#include "DebugTags.def"
#undef MODULE_TAG
#undef MODULE_SUB
#undef MODULE_TAG_END
};

/* ============================================================================
 * 状态存储：所有模块与级别默认全 0（静默），由各模块自行开启
 * ============================================================================ */

UINT32 DebugUtil::enabled = 1u;
alignas(64) UINT64 DebugUtil::eff[MODULE_MAX][LVL_COUNT] = {};
UINT64 DebugUtil::saved_[MODULE_MAX][LVL_COUNT] = {};
volatile UINT64 DebugUtil::spins = 0;

VOID DebugUtil::Init()
{
    static bool initialized = false;
    if (initialized) {
        return;
    }
    initialized = true;

#if !defined(DEBUGUTIL_HOSTED)
    /* DebugUtil 全局 boot-arg 仅处理开机屏幕日志开关 */
    UINT32 vcon = 1u;
    if (PE_parse_boot_argn("dagu-video-console", &vcon, static_cast<int>(sizeof(vcon)))) {
        SetVideoConsole(vcon != 0u);
    }
#endif
}

VOID DebugUtil::Enable(bool on)
{
    const UINT32 en = on ? 1u : 0u;
    __atomic_store_n(&enabled, en, __ATOMIC_RELAXED);

    for (UINT32 m = 0; m < static_cast<UINT32>(MODULE_MAX); ++m) {
        for (UINT32 l = 0; l < static_cast<UINT32>(LVL_COUNT); ++l) {
            const UINT64 val = on ? saved_[m][l] : MASK_SUB_NONE;
            __atomic_store_n(&eff[m][l], val, __ATOMIC_RELAXED);
        }
    }
}

VOID DebugUtil::SetMask(ModuleTag mod, LevelIdx lvl, UINT64 subMask)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX) ||
        static_cast<UINT32>(lvl) >= static_cast<UINT32>(LVL_COUNT)) {
        return;
    }
    saved_[mod][lvl] = subMask;
    const UINT64 val = IsEnabled() ? subMask : MASK_SUB_NONE;
    __atomic_store_n(&eff[mod][lvl], val, __ATOMIC_RELAXED);
}

VOID DebugUtil::SetMasks(ModuleTag mod, UINT32 levelMask, UINT64 subMask)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX)) {
        return;
    }
    const bool en = IsEnabled();
    for (UINT32 l = 0; l < static_cast<UINT32>(LVL_COUNT); ++l) {
        if ((levelMask & (1u << l)) == 0u) {
            continue;
        }
        saved_[mod][l] = subMask;
        __atomic_store_n(&eff[mod][l], en ? subMask : MASK_SUB_NONE, __ATOMIC_RELAXED);
    }
}

UINT64 DebugUtil::GetMask(ModuleTag mod, LevelIdx lvl)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX) ||
        static_cast<UINT32>(lvl) >= static_cast<UINT32>(LVL_COUNT)) {
        return MASK_SUB_NONE;
    }
    return saved_[mod][lvl];
}

VOID DebugUtil::ApplyBootArgs(ModuleTag mod, UINT32 levelMask)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX)) {
        return;
    }
    Init();

#if !defined(DEBUGUTIL_HOSTED)
    static const CHAR8 kLvlChar[LVL_COUNT] = { 'v', 'd', 'i', 'w', 'e' };
    const CHAR8 *argName = kModuleTable[mod].argName;

    for (UINT32 l = 0; l < static_cast<UINT32>(LVL_COUNT); ++l) {
        if ((levelMask & (1u << l)) == 0u) {
            continue;
        }
        CHAR8 key[256];
        snprintf(key, sizeof(key), "dagu-log-%s-%c", argName, kLvlChar[l]);

        UINT64 mask64 = 0ULL;
        if (PE_parse_boot_argn(key, &mask64, static_cast<int>(sizeof(mask64)))) {
            SetMask(mod, static_cast<LevelIdx>(l), mask64);
        }
    }
#else
    (VOID)levelMask;
#endif
}

VOID DebugUtil::SetVideoConsole(bool on)
{
#if !defined(DEBUGUTIL_HOSTED)
    __atomic_store_n(&dagu_video_console_active, on ? 1 : 0, __ATOMIC_RELAXED);
#else
    (VOID)on;
#endif
}

bool DebugUtil::IsVideoConsoleActive()
{
#if !defined(DEBUGUTIL_HOSTED)
    return __atomic_load_n(&dagu_video_console_active, __ATOMIC_RELAXED) != 0;
#else
    return false;
#endif
}

const CHAR8 *DebugUtil::ModuleName(ModuleTag mod)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX)) {
        return "?";
    }
    return kModuleTable[mod].name;
}

const CHAR8 *DebugUtil::SubName(ModuleTag mod, UINT32 subBit)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX)) {
        return "?";
    }
    const ModuleMeta &meta = kModuleTable[mod];
    /* 常见顺序编号 O(1) 命中 */
    if (subBit < meta.subCount && meta.subs[subBit].bit == subBit) {
        return meta.subs[subBit].name;
    }
    for (UINT32 i = 0; i < meta.subCount; ++i) {
        if (meta.subs[i].bit == subBit) {
            return meta.subs[i].name;
        }
    }
    return "?";
}

const DebugUtil::ModuleMeta *DebugUtil::GetModuleMeta(ModuleTag mod)
{
    if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX)) {
        return NULL;
    }
    return &kModuleTable[mod];
}

VOID DebugUtil::LogPrint(const CHAR8 *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);

#if defined(DEBUGUTIL_HOSTED)
    vfprintf(stderr, fmt, ap);
#else
    if (__atomic_load_n(&dagu_video_console_active, __ATOMIC_RELAXED) != 0) {
        /* 开机早期屏幕日志开启：走 kprintf（同时输出到帧缓冲与 msgbuf） */
        CHAR8 buf[512];
        vsnprintf(buf, sizeof(buf), fmt, ap);
        kprintf("%s", buf);
    } else {
        /* 进桌面后或 dagu-video-console=0：不关中断、不画屏，
         * 按 XNU os_log 同款协议加 bsd_log_lock(oslog_is_safe()) 原子写入 msgbuf */
        const bool safe = (oslog_is_safe() != 0);
        if (bsd_log_lock(safe)) {
            vprintf_log_locked(fmt, ap, false);
            bsd_log_unlock();
            logwakeup();
        }
    }
#endif

    va_end(ap);
}

VOID DebugUtil::spin(bool enable, const CHAR8 *str)
{
    if (!enable) {
        return;
    }
    LOG_ALWAYS(TAG_DEBUG, DEBUG_CORE, "spinning %s\n", (str != NULL) ? str : "?");
    while (1) {
        /* volatile 自增在 C++20 被弃用；用显式读改写，内核 -Werror 下仍可通过 */
        spins = (UINT64)spins + 1u;
    }
}

VOID DebugUtil::panic_now(const CHAR8 *str)
{
    LOG_ALWAYS(TAG_DEBUG, DEBUG_CORE, "unconditional panic request: %s\n",
               (str != NULL) ? str : "?");
#if defined(DEBUGUTIL_HOSTED)
    abort();
#else
    /* 裸 panic：**故意不做任何预 flush**，用于验证 patches/xnu/dagu-log-kprintf-panic.patch
     * 挂在 panic_trap_to_debugger() / Debugger() / SavePanicInfo() 的三级落盘钩子本身。 */
    panic("DAGU-FORCED %s", (str != NULL) ? str : "?");
#endif
}
