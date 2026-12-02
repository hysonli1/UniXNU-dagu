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
void boot_log_panic_flush(void) __attribute__((weak_import));
}

UINT32 DebugUtil::enabled = 1;

#define DEBUG_TAG_AS_DEFAULT(id, nm) (UINT32)MASK_DEFAULT,
UINT32 DebugUtil::level[TAG_MAX] = {
    DEBUG_TAG_LIST(DEBUG_TAG_AS_DEFAULT)
};
#undef DEBUG_TAG_AS_DEFAULT

#define DEBUG_TAG_AS_NAME(id, nm) nm,
const CHAR8 *const DebugUtil::name[TAG_MAX] = {
    DEBUG_TAG_LIST(DEBUG_TAG_AS_NAME)
};
#undef DEBUG_TAG_AS_NAME

VOID DebugUtil::Enable(bool on)
{
    enabled = on ? 1u : 0u;
}

bool DebugUtil::IsEnabled()
{
    return (enabled != 0u);
}

VOID DebugUtil::SetLevel(Tag tag, UINT32 mask)
{
    if (static_cast<UINT32>(tag) < static_cast<UINT32>(TAG_MAX)) {
        level[tag] = mask;
    }
}

VOID DebugUtil::SetAll(UINT32 mask)
{
    for (UINT32 i = 0; i < static_cast<UINT32>(TAG_MAX); ++i) {
        level[i] = mask;
    }
}

UINT32 DebugUtil::GetLevel(Tag tag)
{
    return (static_cast<UINT32>(tag) < static_cast<UINT32>(TAG_MAX))
               ? level[tag] : MASK_NONE;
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

/* 自旋会把整台机器冻住，而 BootLog 的 writer 是个内核线程：smp=0 下没有第二个核，
 * 内核态又只有 AST_URGENT 才在中断返回时抢占，所以 writer 永远轮不到 —— 本次启动
 * 一条日志都落不了盘，强制重启后 dd 读到的是上一次启动的内容。
 * 这里在进循环前、以及循环中每 ~500 ms 主动提交一轮，保证断点位置一定在盘上。 */
#ifndef DEBUGUTIL_HOSTED
extern "C" int  boot_log_flush_now(void) __attribute__((weak_import));
#endif

namespace {

uint64_t SpinNowMs()
{
#ifndef DEBUGUTIL_HOSTED
    uint64_t f = 0, c = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(c));
    if (!f) f = 19200000;
    return c / (f / 1000u ? f / 1000u : 1u);
#else
    return 0;   /* host: no cycle counter, so the throttle never fires */
#endif
}

/* 日志上下文：先落盘一次，长自旋里按时间节流再落。 */
VOID PersistBeforeSpin()
{
#ifndef DEBUGUTIL_HOSTED
    if (&boot_log_flush_now && boot_log_flush_now) (void)boot_log_flush_now();
#endif
}

} // namespace

VOID DebugUtil::spin_mark(bool enable, const CHAR8 *str, INT32 input)
{
    if (!enable) {
        return;
    }

    INT32 diag = -1;
    PE_parse_boot_argn("debug-point-value", &diag, sizeof(INT32));

    if (diag != input) return;

    LOG_ERROR(TAG_DEBUG, "spining %s, breakpointt=%d\n", (str != NULL) ? str : "?", input);
    PersistBeforeSpin();
    uint64_t next = SpinNowMs() + 500u;
    while (1) {
        /* volatile 自增在 C++20 被弃用；用显式读改写，内核 -Werror 下仍可通过。 */
        spins = (UINT64)spins + 1u;
        if (SpinNowMs() >= next) {
            next += 500u;
            PersistBeforeSpin();
        }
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
     * panic_mark() 会先 boot_log_flush_now() + boot_log_panic_flush()，所以它成功只能证明
     * "预 flush 有用"，不能证明 XNU panic 钩子本身有效。本函数要回答的是后者：
     * 真实致命错误直接 panic() 时，patches/xnu/dagu-panic-logging.patch 挂在
     * panic_trap_to_debugger() 首行 / Debugger() / SavePanicInfo() 的三级落盘是否生效。
     *
     * 判据：state 应到 6（至少 5），msgbuf 尾部应有本函数的 panic 文本与 [dagu] bt 回溯。
     * 若 state 停在 2，说明钩子没被调用 —— 那么此前所有 panic 落盘的成功都来自预 flush。 */
    panic("DAGU-FORCED %s", (str != NULL) ? str : "?");
#endif
}

VOID DebugUtil::panic_mark(bool enable, const CHAR8 *str, INT32 input)
{
    if (!enable) return;

    INT32 diag = -1;
    PE_parse_boot_argn("debug-point-value", &diag, sizeof(INT32));
    if (diag != input) return;

    LOG_ERROR(TAG_DEBUG, "panic at breakpoint %s input=%d\n", (str != NULL) ? str : "?", input);
#ifdef DEBUGUTIL_HOSTED
    abort();
#else
    /* Write msgbuf + state-5 header to the unixnu partition before the panic path
     * takes over; XNU's panic log init (gPanicBase) may be unavailable on this
     * board, so the patch hook cannot be relied on. */
    if (boot_log_flush_now) (void)boot_log_flush_now();
    if (boot_log_panic_flush) boot_log_panic_flush();
    panic("DAGU-BP %s input=%d", (str != NULL) ? str : "?", input);
#endif
}
