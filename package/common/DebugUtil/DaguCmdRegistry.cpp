/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 0 decoupled console command family registry implementation (Wave 4 W4-3).
 *
 * Zero IOKit, zero heap, zero libc, zero static constructors: every file-scope object is
 * zero-initialised .bss. A 1-byte TAS atomic spinlock guards mutations and candidate snapshots,
 * and is always released before calling any handler or emit callback.
 */
#include "DaguCmdRegistry.h"

namespace {

struct CmdSlot {
    BOOL             active;
    UINT64           regOrder;
    CHAR8            family[DAGU_CMD_FAMILY_MAX];
    CHAR8            prefix[DAGU_CMD_PREFIX_MAX];
    CHAR8            helpLine[DAGU_CMD_HELP_MAX];
    CHAR8            features[DAGU_CMD_FEATURES_MAX];
    DaguCmdHandlerFn handler;
};

struct DispatchCandidate {
    DaguCmdHandlerFn handler;
    UINT32           matchLen;
    UINT64           regOrder;
    BOOL             isFallback;
};

/* All file-scope state lives in zero-initialised .bss (0 __mod_init_func slots). */
volatile UINT8 gLock;
CmdSlot        gSlots[DAGU_CMD_MAX_FAMILIES];
UINT32         gActiveCount;
UINT64         gNextRegOrder;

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

inline BOOL IsHorizSpace(CHAR8 c)
{
    return (c == ' ' || c == '\t') ? TRUE : FALSE;
}

inline BOOL IsTokenDelim(CHAR8 c)
{
    return (c == '\0' || c == ' ' || c == '\t' || c == '\r' || c == '\n') ? TRUE : FALSE;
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

UINTN StrCopyTrunc(CHAR8 *dst, UINTN dstCap, const CHAR8 *src)
{
    if (dstCap == 0u) {
        return 0u;
    }
    UINTN i = 0u;
    if (src != nullptr) {
        while (i + 1u < dstCap && src[i] != '\0') {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
    return i;
}

VOID ZeroBytes(VOID *ptr, UINTN bytes)
{
    UINT8 *p = static_cast<UINT8 *>(ptr);
    for (UINTN i = 0u; i < bytes; ++i) {
        p[i] = 0u;
    }
}

/* Validate a non-empty prefix string: must contain at least one non-empty comma-separated token. */
BOOL PrefixSpecValid(const CHAR8 *prefix)
{
    if (prefix == nullptr || prefix[0] == '\0') {
        return TRUE; /* fallback wildcard */
    }
    const CHAR8 *p = prefix;
    while (*p != '\0') {
        while (*p == ',' || IsHorizSpace(*p) != FALSE) {
            ++p;
        }
        const CHAR8 *start = p;
        while (*p != '\0' && *p != ',') {
            ++p;
        }
        const CHAR8 *end = p;
        while (end > start && IsHorizSpace(end[-1]) != FALSE) {
            --end;
        }
        if (end > start) {
            return TRUE;
        }
    }
    return FALSE;
}

/* Compute the longest matching token length in `prefixSpec` against `trimmedCmd`.
 * Returns 0 if no token matches. */
UINT32 BestPrefixMatchLen(const CHAR8 *prefixSpec, const CHAR8 *trimmedCmd)
{
    UINT32 best = 0u;
    const CHAR8 *p = prefixSpec;

    while (*p != '\0') {
        while (*p == ',' || IsHorizSpace(*p) != FALSE) {
            ++p;
        }
        const CHAR8 *start = p;
        while (*p != '\0' && *p != ',') {
            ++p;
        }
        const CHAR8 *end = p;
        while (end > start && IsHorizSpace(end[-1]) != FALSE) {
            --end;
        }
        if (end <= start) {
            continue;
        }

        const UINTN tokLen = static_cast<UINTN>(end - start);
        BOOL matched = TRUE;
        for (UINTN i = 0u; i < tokLen; ++i) {
            if (trimmedCmd[i] != start[i]) {
                matched = FALSE;
                break;
            }
        }
        if (matched == FALSE) {
            continue;
        }

        /* Dot-terminated prefix ("sensor.", "usb.mux.") matches any suffix;
         * non-dot token ("log", "replay") requires an exact token boundary. */
        if (start[tokLen - 1u] != '.' && IsTokenDelim(trimmedCmd[tokLen]) == FALSE) {
            continue;
        }

        if (static_cast<UINT32>(tokLen) > best) {
            best = static_cast<UINT32>(tokLen);
        }
    }

    return best;
}

/* Ordering predicate: returns TRUE if candidate `a` should be tried before `b`. */
BOOL CandidateBefore(const DispatchCandidate &a, const DispatchCandidate &b)
{
    if (a.isFallback != b.isFallback) {
        return (a.isFallback == FALSE) ? TRUE : FALSE;
    }
    if (a.isFallback == FALSE && a.matchLen != b.matchLen) {
        return (a.matchLen > b.matchLen) ? TRUE : FALSE;
    }
    return (a.regOrder < b.regOrder) ? TRUE : FALSE;
}

/* Copy `src` into `dst` trimming leading/trailing horizontal spaces. Returns resulting length. */
UINTN CopyTrimmed(CHAR8 *dst, UINTN dstCap, const CHAR8 *src)
{
    if (dstCap == 0u) {
        return 0u;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return 0u;
    }
    while (IsHorizSpace(*src) != FALSE) {
        ++src;
    }
    UINTN len = StrLenBounded(src, dstCap - 1u);
    while (len > 0u && IsHorizSpace(src[len - 1u]) != FALSE) {
        --len;
    }
    for (UINTN i = 0u; i < len; ++i) {
        dst[i] = src[i];
    }
    dst[len] = '\0';
    return len;
}

} /* namespace */

extern "C" BOOL dagu_cmd_register(const CHAR8 *family, const CHAR8 *prefix, const CHAR8 *help_line,
                                  const CHAR8 *features, DaguCmdHandlerFn handler)
{
    if (family == nullptr || family[0] == '\0' || handler == nullptr) {
        return FALSE;
    }
    if (StrLenBounded(family, DAGU_CMD_FAMILY_MAX) >= DAGU_CMD_FAMILY_MAX) {
        return FALSE;
    }

    const CHAR8 *normPrefix = (prefix != nullptr) ? prefix : "";
    if (StrLenBounded(normPrefix, DAGU_CMD_PREFIX_MAX) >= DAGU_CMD_PREFIX_MAX) {
        return FALSE;
    }
    if (PrefixSpecValid(normPrefix) == FALSE) {
        return FALSE;
    }

    LockAcquire();

    UINT32 freeIdx = DAGU_CMD_MAX_FAMILIES;
    for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
        if (gSlots[i].active == FALSE) {
            if (freeIdx == DAGU_CMD_MAX_FAMILIES) {
                freeIdx = i;
            }
            continue;
        }
        if (StrEq(gSlots[i].family, family) != FALSE) {
            const BOOL same = (gSlots[i].handler == handler &&
                               StrEq(gSlots[i].prefix, normPrefix) != FALSE)
                                  ? TRUE
                                  : FALSE;
            LockRelease();
            return same;
        }
    }

    if (freeIdx == DAGU_CMD_MAX_FAMILIES) {
        LockRelease();
        return FALSE;
    }

    CmdSlot &slot = gSlots[freeIdx];
    slot.active   = TRUE;
    slot.regOrder = ++gNextRegOrder;
    StrCopyTrunc(slot.family, sizeof(slot.family), family);
    StrCopyTrunc(slot.prefix, sizeof(slot.prefix), normPrefix);
    StrCopyTrunc(slot.helpLine, sizeof(slot.helpLine), help_line);
    StrCopyTrunc(slot.features, sizeof(slot.features), features);
    slot.handler = handler;
    ++gActiveCount;

    LockRelease();
    return TRUE;
}

extern "C" BOOL dagu_cmd_unregister(const CHAR8 *family)
{
    if (family == nullptr || family[0] == '\0') {
        return FALSE;
    }

    LockAcquire();
    for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
        if (gSlots[i].active != FALSE && StrEq(gSlots[i].family, family) != FALSE) {
            ZeroBytes(&gSlots[i], sizeof(gSlots[i]));
            if (gActiveCount > 0u) {
                --gActiveCount;
            }
            LockRelease();
            return TRUE;
        }
    }
    LockRelease();
    return FALSE;
}

extern "C" BOOL dagu_cmd_dispatch(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx)
{
    if (cmd == nullptr) {
        return FALSE;
    }

    const CHAR8 *trimmed = cmd;
    while (IsHorizSpace(*trimmed) != FALSE) {
        ++trimmed;
    }
    if (*trimmed == '\0') {
        return FALSE;
    }

    DispatchCandidate cands[DAGU_CMD_MAX_FAMILIES];
    UINT32 candCount = 0u;

    LockAcquire();
    for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
        const CmdSlot &slot = gSlots[i];
        if (slot.active == FALSE || slot.handler == nullptr) {
            continue;
        }
        if (slot.prefix[0] == '\0') {
            cands[candCount].handler    = slot.handler;
            cands[candCount].matchLen   = 0u;
            cands[candCount].regOrder   = slot.regOrder;
            cands[candCount].isFallback = TRUE;
            ++candCount;
        } else {
            const UINT32 matchLen = BestPrefixMatchLen(slot.prefix, trimmed);
            if (matchLen > 0u) {
                cands[candCount].handler    = slot.handler;
                cands[candCount].matchLen   = matchLen;
                cands[candCount].regOrder   = slot.regOrder;
                cands[candCount].isFallback = FALSE;
                ++candCount;
            }
        }
    }
    LockRelease();

    /* Insertion sort (N <= 32): longest prefix first, tie-break by registration order,
     * followed by fallback matchers in registration order. */
    for (UINT32 i = 1u; i < candCount; ++i) {
        const DispatchCandidate key = cands[i];
        UINT32 j = i;
        while (j > 0u && CandidateBefore(key, cands[j - 1u]) != FALSE) {
            cands[j] = cands[j - 1u];
            --j;
        }
        cands[j] = key;
    }

    for (UINT32 i = 0u; i < candCount; ++i) {
        if (cands[i].handler(cmd, emit, ctx) != FALSE) {
            return TRUE;
        }
    }
    return FALSE;
}

extern "C" UINT32 dagu_cmd_count(VOID)
{
    LockAcquire();
    const UINT32 count = gActiveCount;
    LockRelease();
    return count;
}

extern "C" VOID dagu_cmd_emit_help(DaguCmdEmitFn emit, VOID *ctx)
{
    if (emit == nullptr) {
        return;
    }

    UINT64 lastOrder = 0u;
    for (;;) {
        CHAR8 lineBuf[DAGU_CMD_HELP_MAX + 2u];
        UINTN lineLen = 0u;
        BOOL found = FALSE;

        LockAcquire();
        UINT32 bestIdx = DAGU_CMD_MAX_FAMILIES;
        for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
            const CmdSlot &slot = gSlots[i];
            if (slot.active == FALSE || slot.regOrder <= lastOrder || slot.helpLine[0] == '\0') {
                continue;
            }
            if (bestIdx == DAGU_CMD_MAX_FAMILIES ||
                slot.regOrder < gSlots[bestIdx].regOrder) {
                bestIdx = i;
            }
        }
        if (bestIdx != DAGU_CMD_MAX_FAMILIES) {
            lineLen   = StrCopyTrunc(lineBuf, DAGU_CMD_HELP_MAX, gSlots[bestIdx].helpLine);
            lastOrder = gSlots[bestIdx].regOrder;
            found     = TRUE;
        }
        LockRelease();

        if (found == FALSE) {
            break;
        }
        if (lineLen > 0u && lineBuf[lineLen - 1u] != '\n') {
            lineBuf[lineLen++] = '\n';
            lineBuf[lineLen]   = '\0';
        }
        emit(ctx, lineBuf);
    }
}

extern "C" VOID dagu_cmd_emit_features(DaguCmdEmitFn emit, VOID *ctx)
{
    if (emit == nullptr) {
        return;
    }

    UINT64 lastOrder = 0u;
    BOOL emittedAny  = FALSE;

    for (;;) {
        CHAR8 featBuf[DAGU_CMD_FEATURES_MAX];
        UINTN featLen = 0u;
        BOOL found    = FALSE;

        LockAcquire();
        UINT32 bestIdx = DAGU_CMD_MAX_FAMILIES;
        for (UINT32 i = 0u; i < DAGU_CMD_MAX_FAMILIES; ++i) {
            const CmdSlot &slot = gSlots[i];
            if (slot.active == FALSE || slot.regOrder <= lastOrder || slot.features[0] == '\0') {
                continue;
            }
            if (bestIdx == DAGU_CMD_MAX_FAMILIES ||
                slot.regOrder < gSlots[bestIdx].regOrder) {
                bestIdx = i;
            }
        }
        if (bestIdx != DAGU_CMD_MAX_FAMILIES) {
            featLen   = CopyTrimmed(featBuf, sizeof(featBuf), gSlots[bestIdx].features);
            lastOrder = gSlots[bestIdx].regOrder;
            found     = TRUE;
        }
        LockRelease();

        if (found == FALSE) {
            break;
        }
        if (featLen == 0u) {
            continue;
        }
        if (emittedAny != FALSE) {
            emit(ctx, " ");
        }
        emit(ctx, featBuf);
        emittedAny = TRUE;
    }
}

extern "C" VOID dagu_cmd_reset_for_test(VOID)
{
    LockAcquire();
    ZeroBytes(gSlots, sizeof(gSlots));
    gActiveCount  = 0u;
    gNextRegOrder = 0u;
    LockRelease();
}
