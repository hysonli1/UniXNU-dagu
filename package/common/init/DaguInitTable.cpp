/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 0 explicit boot initialization table implementation (Wave 4 W4-2).
 *
 * Zero IOKit, zero heap, zero libc, zero static constructors: every file-scope object is
 * zero-initialised .bss. A 1-byte TAS atomic spinlock guards table mutations and slot selection,
 * and is always released before invoking any registered callback.
 */
#include "DaguInitTable.h"

namespace {

constexpr UINT8 kStatePending = 0u;
constexpr UINT8 kStateRunning = 1u;
constexpr UINT8 kStateRan     = 2u;

struct InitSlot {
    CHAR8         name[DAGU_INIT_NAME_MAX];
    DaguInitLevel level;
    UINT16        priority;
    UINT8         state;
    UINT32        flags;
    UINT32        regOrder;
    UINT32        runSeq;
    DaguInitFn    fn;
};

/* All file-scope state lives in zero-initialised .bss (0 __mod_init_func slots). */
volatile UINT8 gLock;
InitSlot       gSlots[DAGU_INIT_MAX_ENTRIES];
UINT32         gCount;
UINT32         gNextRegOrder;
UINT32         gRunSeq;

inline VOID SpinHint(VOID)
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#endif
}

inline VOID LockAcquire(VOID)
{
    while (__atomic_test_and_set(&gLock, __ATOMIC_ACQUIRE) != 0) {
        SpinHint();
    }
}

inline VOID LockRelease(VOID)
{
    __atomic_clear(&gLock, __ATOMIC_RELEASE);
}

inline BOOL ValidLevel(DaguInitLevel level)
{
    return (static_cast<UINT32>(level) < static_cast<UINT32>(DAGU_INIT_LEVEL_COUNT)) ? TRUE : FALSE;
}

UINTN StrLenBounded(const CHAR8 *s, UINTN limit)
{
    UINTN n = 0u;
    while (n < limit && s[n] != '\0') {
        ++n;
    }
    return n;
}

BOOL StrEq(const CHAR8 *a, const CHAR8 *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return FALSE;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0') ? TRUE : FALSE;
}

VOID StrCopyExact(CHAR8 *dst, UINTN dstCap, const CHAR8 *src)
{
    UINTN i = 0u;
    while (i + 1u < dstCap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    if (dstCap > 0u) {
        dst[i] = '\0';
    }
}

VOID ZeroBytes(VOID *ptr, UINTN bytes)
{
    UINT8 *p = static_cast<UINT8 *>(ptr);
    for (UINTN i = 0u; i < bytes; ++i) {
        p[i] = 0u;
    }
}

} /* namespace */

extern "C" BOOL dagu_init_register(const CHAR8 *name, DaguInitLevel level, UINT16 priority,
                                   VOID (*fn)(VOID), UINT32 flags)
{
    if (name == nullptr || name[0] == '\0') {
        return FALSE;
    }
    if (StrLenBounded(name, DAGU_INIT_NAME_MAX) >= DAGU_INIT_NAME_MAX) {
        return FALSE;
    }
    if (ValidLevel(level) == FALSE) {
        return FALSE;
    }
    if (fn == nullptr && (flags & DAGU_INIT_FLAG_OPTIONAL) == 0u) {
        return FALSE;
    }

    LockAcquire();

    for (UINT32 i = 0u; i < gCount; ++i) {
        if (StrEq(gSlots[i].name, name) != FALSE) {
            const BOOL same = (gSlots[i].level == level &&
                               gSlots[i].priority == priority &&
                               gSlots[i].fn == fn &&
                               gSlots[i].flags == flags)
                                  ? TRUE
                                  : FALSE;
            LockRelease();
            return same;
        }
    }

    if (fn == nullptr) {
        /* DAGU_INIT_FLAG_OPTIONAL verified above and no conflicting name exists: skip cleanly. */
        LockRelease();
        return TRUE;
    }

    if (gCount >= DAGU_INIT_MAX_ENTRIES) {
        LockRelease();
        return FALSE;
    }

    InitSlot &slot = gSlots[gCount];
    StrCopyExact(slot.name, sizeof(slot.name), name);
    slot.level    = level;
    slot.priority = priority;
    slot.state    = kStatePending;
    slot.flags    = flags;
    slot.regOrder = gNextRegOrder++;
    slot.runSeq   = 0u;
    slot.fn       = fn;
    ++gCount;

    LockRelease();
    return TRUE;
}

extern "C" BOOL dagu_init_register_table(const DaguInitEntry *entries, UINT32 count)
{
    if (count == 0u) {
        return TRUE;
    }
    if (entries == nullptr) {
        return FALSE;
    }
    for (UINT32 i = 0u; i < count; ++i) {
        const DaguInitEntry &e = entries[i];
        if (dagu_init_register(e.name, e.level, e.priority, e.fn, e.flags) == FALSE) {
            return FALSE;
        }
    }
    return TRUE;
}

extern "C" UINT32 dagu_init_run_level(DaguInitLevel level)
{
    if (ValidLevel(level) == FALSE) {
        return 0u;
    }

    UINT32 executed = 0u;
    LockAcquire();

    for (;;) {
        UINT32 bestIdx = DAGU_INIT_MAX_ENTRIES;
        for (UINT32 i = 0u; i < gCount; ++i) {
            const InitSlot &s = gSlots[i];
            if (s.level != level || s.state != kStatePending) {
                continue;
            }
            if (bestIdx == DAGU_INIT_MAX_ENTRIES ||
                s.priority < gSlots[bestIdx].priority ||
                (s.priority == gSlots[bestIdx].priority &&
                 s.regOrder < gSlots[bestIdx].regOrder)) {
                bestIdx = i;
            }
        }

        if (bestIdx == DAGU_INIT_MAX_ENTRIES) {
            break;
        }

        InitSlot &chosen = gSlots[bestIdx];
        chosen.state     = kStateRunning;
        chosen.runSeq    = ++gRunSeq;
        const UINT32 seq = chosen.runSeq;
        DaguInitFn fn    = chosen.fn;
        LockRelease();

        fn();

        LockAcquire();
        if (bestIdx < gCount && gSlots[bestIdx].state == kStateRunning &&
            gSlots[bestIdx].runSeq == seq) {
            gSlots[bestIdx].state = kStateRan;
        }
        ++executed;
    }

    LockRelease();
    return executed;
}

extern "C" UINT32 dagu_init_run_range(DaguInitLevel from_level, DaguInitLevel to_level)
{
    if (ValidLevel(from_level) == FALSE || ValidLevel(to_level) == FALSE) {
        return 0u;
    }
    const UINT32 first = static_cast<UINT32>(from_level);
    const UINT32 last  = static_cast<UINT32>(to_level);
    if (first > last) {
        return 0u;
    }

    UINT32 total = 0u;
    for (UINT32 lvl = first; lvl <= last; ++lvl) {
        total += dagu_init_run_level(static_cast<DaguInitLevel>(lvl));
    }
    return total;
}

extern "C" UINT32 dagu_init_run_all(VOID)
{
    return dagu_init_run_range(DAGU_INIT_L0_CORE, DAGU_INIT_L6_LATE_GPU);
}

extern "C" UINT32 dagu_init_entry_count(VOID)
{
    LockAcquire();
    const UINT32 count = gCount;
    LockRelease();
    return count;
}

extern "C" BOOL dagu_init_get_record(UINT32 index, DaguInitRecord *out)
{
    if (out == nullptr) {
        return FALSE;
    }

    LockAcquire();
    if (index >= gCount) {
        LockRelease();
        return FALSE;
    }
    const InitSlot &s = gSlots[index];
    out->name      = s.name;
    out->level     = s.level;
    out->priority  = s.priority;
    out->flags     = s.flags;
    out->reg_order = s.regOrder;
    out->ran       = (s.state == kStateRan) ? TRUE : FALSE;
    out->run_seq   = s.runSeq;
    LockRelease();
    return TRUE;
}

extern "C" BOOL dagu_init_has_run(const CHAR8 *name)
{
    if (name == nullptr || name[0] == '\0') {
        return FALSE;
    }

    BOOL result = FALSE;
    LockAcquire();
    for (UINT32 i = 0u; i < gCount; ++i) {
        if (StrEq(gSlots[i].name, name) != FALSE) {
            result = (gSlots[i].state == kStateRan) ? TRUE : FALSE;
            break;
        }
    }
    LockRelease();
    return result;
}

extern "C" const CHAR8 *dagu_init_level_name(DaguInitLevel level)
{
    static const CHAR8 *const kLevelNames[DAGU_INIT_LEVEL_COUNT] = {
        "L0_CORE",
        "L1_SOC",
        "L2_STORAGE",
        "L3_EARLY_SERVICES",
        "L4_PERIPHERALS",
        "L5_POST_PERIPH",
        "L6_LATE_GPU",
    };
    const UINT32 idx = static_cast<UINT32>(level);
    return (idx < static_cast<UINT32>(DAGU_INIT_LEVEL_COUNT)) ? kLevelNames[idx] : "UNKNOWN";
}

extern "C" VOID dagu_init_reset_for_test(VOID)
{
    LockAcquire();
    ZeroBytes(gSlots, sizeof(gSlots));
    gCount        = 0u;
    gNextRegOrder = 0u;
    gRunSeq       = 0u;
    LockRelease();
}
