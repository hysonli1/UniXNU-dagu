#include "DebugUtil/DebugUtil.h"
#include <mach/boolean.h>

#if defined(DEBUGUTIL_HOSTED)
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

extern "C" VOID kprintf(const CHAR8 *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
#endif

extern "C" {
BOOL PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, UINT32 max_len);
void panic(const char *string, ...);
}

UINT32 DebugUtil::enabled = 1;

#define DEBUG_TAG_AS_DEFAULT(id, nm) (UINT32)MASK_DEFAULT,
alignas(64) UINT32 DebugUtil::level[TAG_MAX] = {
    DEBUG_TAG_LIST(DEBUG_TAG_AS_DEFAULT)
};

UINT32 DebugUtil::saved_level_[TAG_MAX] = {
    DEBUG_TAG_LIST(DEBUG_TAG_AS_DEFAULT)
};
#undef DEBUG_TAG_AS_DEFAULT

VOID DebugUtil::Enable(bool on)
{
    const UINT32 en = on ? 1u : 0u;
    __atomic_store_n(&enabled, en, __ATOMIC_RELAXED);
    for (UINT32 i = 0; i < static_cast<UINT32>(TAG_MAX); ++i) {
        const UINT32 eff = en ? saved_level_[i] : static_cast<UINT32>(MASK_NONE);
        __atomic_store_n(&level[i], eff, __ATOMIC_RELAXED);
    }
}

VOID DebugUtil::SetLevel(Tag tag, UINT32 mask)
{
    if (static_cast<UINT32>(tag) < static_cast<UINT32>(TAG_MAX)) {
        saved_level_[tag] = mask;
        const UINT32 eff = IsEnabled() ? mask : static_cast<UINT32>(MASK_NONE);
        __atomic_store_n(&level[tag], eff, __ATOMIC_RELAXED);
    }
}

VOID DebugUtil::SetAll(UINT32 mask)
{
    const bool en = IsEnabled();
    for (UINT32 i = 0; i < static_cast<UINT32>(TAG_MAX); ++i) {
        saved_level_[i] = mask;
        const UINT32 eff = en ? mask : static_cast<UINT32>(MASK_NONE);
        __atomic_store_n(&level[i], eff, __ATOMIC_RELAXED);
    }
}

VOID DebugUtil::InitFromBootArgs()
{
    static bool initialized = false;
    if (initialized) return;
    initialized = true;

#ifndef DEBUGUTIL_HOSTED
    UINT32 val = 0;
    if (PE_parse_boot_argn("dagu-log-enable", &val, sizeof(val))) {
        Enable(val != 0u);
    }
    if (PE_parse_boot_argn("dagu-log-mask", &val, sizeof(val))) {
        SetAll(val & MASK_ALL);
    }
    static const struct {
        Tag         tag;
        const CHAR8 *arg;
    } kTagArgs[] = {
        { TAG_CORE,      "dagu-log-core"    },
        { TAG_UFS,       "dagu-log-ufs"     },
        { TAG_GPU,       "dagu-log-gpu"     },
        { TAG_CPU,       "dagu-log-cpu"     },
        { TAG_DISPLAY,   "dagu-log-display" },
        { TAG_BLUETOOTH, "dagu-log-bt"      },
        { TAG_WIFI,      "dagu-log-wifi"    },
        { TAG_TOUCH,     "dagu-log-touch"   },
        { TAG_AUDIO,     "dagu-log-audio"   },
        { TAG_TOOL,      "dagu-log-tool"    },
        { TAG_DEBUG,     "dagu-log-debug"   },
    };
    for (UINT32 i = 0; i < (UINT32)(sizeof(kTagArgs) / sizeof(kTagArgs[0])); ++i) {
        val = 0;
        if (PE_parse_boot_argn(kTagArgs[i].arg, &val, sizeof(val))) {
            SetLevel(kTagArgs[i].tag, val & MASK_ALL);
        }
    }
#endif
}

volatile UINT64 DebugUtil::spins = 0;

VOID DebugUtil::spin(bool enable, const CHAR8 *str)
{
    if (!enable) {
        return;
    }
    LOG_ERROR(TAG_DEBUG, "spining %s\n", (str != NULL) ? str : "?");
    while (1) {
        /* volatile 自增在 C++20 被弃用；用显式读改写，内核 -Werror 下仍可通过。 */
        spins = (UINT64)spins + 1u;
    }
}

VOID DebugUtil::panic_now(const CHAR8 *str)
{
    LOG_ERROR(TAG_DEBUG, "unconditional panic request: %s\n", (str != NULL) ? str : "?");
#ifdef DEBUGUTIL_HOSTED
    abort();
#else
    /* 裸 panic：**故意不做任何预 flush**。
     *
     * 已删除的 panic_mark() 会先 boot_log_flush_now() + boot_log_panic_flush()，所以它成功只能证明
     * "预 flush 有用"，不能证明 XNU panic 钩子本身有效。本函数要回答的是后者：
     * 真实致命错误直接 panic() 时，patches/xnu/dagu-log-kprintf-panic.patch 挂在
     * panic_trap_to_debugger() 首行 / Debugger() / SavePanicInfo() 的三级落盘是否生效。
     *
     * 判据：state 应到 6（至少 5），msgbuf 尾部应有本函数的 panic 文本与 [dagu] bt 回溯。
     * 若 state 停在 2，说明钩子没被调用 —— 那么此前所有 panic 落盘的成功都来自预 flush。 */
    panic("DAGU-FORCED %s", (str != NULL) ? str : "?");
#endif
}
