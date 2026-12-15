/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 可插拔日志中心实现（见 HwMonLogHub.h）。 */
#include "HwMonLogHub.h"

#include "../HWMonitor.h"
#include "HwMonRegistry.h"
#include "HwMonText.h"
#include "KlogRing.h"

namespace {

struct LogSource {
    UINT32 used;
    UINT32 inflight;
    HwMonLogReadFn read_fn;
    VOID *ctx;
    CHAR8 name[HW_MON_MAX_NAME];
};

LogSource gLogs[HW_MON_MAX_LOG_SOURCES];
HwMonKlogReader gKlogReader; /* 内建 "klog" 源的私有游标 */
UINT32 gLogLock;
UINT32 gHubInited;

inline VOID CpuRelax(VOID)
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

inline VOID Lock(VOID)
{
    while (__atomic_exchange_n(&gLogLock, 1u, __ATOMIC_ACQUIRE) != 0u) CpuRelax();
}

inline VOID Unlock(VOID)
{
    __atomic_store_n(&gLogLock, 0u, __ATOMIC_RELEASE);
}

constexpr UINT32 kIdleSpins = 1u << 20;

LogSource *FindLocked(const CHAR8 *name)
{
    if (name == nullptr) return nullptr;
    const UINTN want = HwMonStrLen(name);
    for (UINTN i = 0; i < HW_MON_MAX_LOG_SOURCES; ++i) {
        if (gLogs[i].used == 0u) continue;
        if (HwMonStrLen(gLogs[i].name) != want) continue;
        BOOL same = true;
        for (UINTN k = 0; k < want; ++k) {
            if (gLogs[i].name[k] != name[k]) {
                same = false;
                break;
            }
        }
        if (same) return &gLogs[i];
    }
    return nullptr;
}

LogSource *FindFreeLocked(VOID)
{
    for (UINTN i = 0; i < HW_MON_MAX_LOG_SOURCES; ++i) {
        if (gLogs[i].used == 0u) return &gLogs[i];
    }
    return nullptr;
}

BOOL WaitIdleLocked(LogSource *s)
{
    if (__atomic_load_n(&s->inflight, __ATOMIC_ACQUIRE) == 0u) return true;
    for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
        Unlock();
        CpuRelax();
        Lock();
        if (__atomic_load_n(&s->inflight, __ATOMIC_ACQUIRE) == 0u) return true;
    }
    return __atomic_load_n(&s->inflight, __ATOMIC_ACQUIRE) == 0u;
}

/* 内建 klog：把私有 reader 直接接到环上。 */
INT32 KlogSourceRead(VOID *ctx, UINT64 cursor, CHAR8 *dst, UINTN cap, UINT64 *out_next,
                     UINT64 *out_lost, UINTN *out_len)
{
    return hw_mon_klog_read(static_cast<HwMonKlogReader *>(ctx), cursor, dst, cap, out_next,
                            out_lost, out_len);
}

BOOL RegisterLocked(const CHAR8 *name, HwMonLogReadFn fn, VOID *ctx)
{
    if (name == nullptr || name[0] == '\0' || fn == nullptr) return false;
    if (HwMonStrLen(name) >= HW_MON_MAX_NAME) return false;
    LogSource *s = FindLocked(name);
    if (s == nullptr) s = FindFreeLocked();
    if (s == nullptr) return false;
    if (s->used != 0u && !WaitIdleLocked(s)) return false;
    s->used = 1u;
    s->read_fn = fn;
    s->ctx = ctx;
    (VOID)HwMonCopyText(s->name, sizeof(s->name), name);
    return true;
}

VOID ResetLocked(VOID)
{
    for (UINTN i = 0; i < HW_MON_MAX_LOG_SOURCES; ++i) {
        gLogs[i] = LogSource{};
    }
}

VOID RegisterBuiltins(VOID)
{
    hw_mon_klog_reader_init(&gKlogReader);
    Lock();
    (VOID)RegisterLocked("klog", &KlogSourceRead, &gKlogReader);
    Unlock();
}

} /* namespace */

extern "C" VOID hw_mon_log_hub_init(VOID)
{
    if (__atomic_exchange_n(&gHubInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    RegisterBuiltins();
}

extern "C" VOID hw_mon_log_hub_reset(VOID)
{
    /* 等所有在途读者退出（host 单测专用；生产路径不调用）。 */
    for (UINTN i = 0; i < HW_MON_MAX_LOG_SOURCES; ++i) {
        for (UINT32 spin = 0; spin < kIdleSpins; ++spin) {
            if (__atomic_load_n(&gLogs[i].inflight, __ATOMIC_ACQUIRE) == 0u) break;
            CpuRelax();
        }
    }
    Lock();
    ResetLocked();
    Unlock();
    __atomic_store_n(&gHubInited, 0u, __ATOMIC_RELEASE);
    RegisterBuiltins();
}

extern "C" BOOL hw_mon_log_register(const HwMonLogSourceDesc *desc)
{
    if (desc == nullptr) return false;
    Lock();
    const BOOL ok = RegisterLocked(desc->name, desc->read_fn, desc->ctx);
    Unlock();
    return ok;
}

extern "C" BOOL hw_mon_log_unregister(const CHAR8 *name)
{
    if (name == nullptr || name[0] == '\0') return false;
    Lock();
    LogSource *s = FindLocked(name);
    if (s == nullptr) {
        Unlock();
        return false;
    }
    if (!WaitIdleLocked(s)) {
        Unlock();
        return false;
    }
    *s = LogSource{};
    Unlock();
    return true;
}

extern "C" UINTN hw_mon_log_list(CHAR8 *buf, UINTN cap)
{
    if (buf == nullptr || cap < 2u) return 0u;
    buf[0] = '\0';
    UINTN pos = 0u;
    for (UINTN i = 0; i < HW_MON_MAX_LOG_SOURCES && pos + 1u < cap; ++i) {
        Lock();
        const LogSource s = gLogs[i];
        Unlock();
        if (s.used == 0u) continue;
        pos = HwMonAppendText(buf, cap, pos, s.name);
        pos = HwMonAppendChar(buf, cap, pos, '\n');
    }
    return pos;
}

extern "C" INT32 hw_mon_log_read(const CHAR8 *source, UINT64 cursor, CHAR8 *dst, UINTN cap,
                                 UINT64 *out_next, UINT64 *out_lost, UINTN *out_len)
{
    if (out_next != nullptr) *out_next = cursor;
    if (out_lost != nullptr) *out_lost = 0u;
    if (out_len != nullptr) *out_len = 0u;
    if (source == nullptr) return HW_MON_EINVAL;

    HwMonLogReadFn fn = nullptr;
    VOID *ctx = nullptr;
    Lock();
    LogSource *s = FindLocked(source);
    if (s == nullptr) {
        Unlock();
        return HW_MON_ENOENT;
    }
    s->inflight++;
    fn = s->read_fn;
    ctx = s->ctx;
    Unlock();

    const INT32 rc = fn(ctx, cursor, dst, cap, out_next, out_lost, out_len);

    Lock();
    s->inflight--;
    Unlock();
    return rc;
}
