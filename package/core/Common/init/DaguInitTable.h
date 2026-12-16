/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 0 explicit boot initialization table (Wave 4 W4-2).
 *
 * Replaces ad-hoc probe chains inside unrelated drivers (such as DaguDisplayGlue.cpp) with a
 * single deterministic, 7-level boot registry:
 *
 *   L0_CORE           Core Layer 0 services (DebugUtil / HWMonitor hw_mon_init)   [D8-3]
 *   L1_SOC            SoC authorities (RPMh / SPMI / Clk / TLMM / SMMU Adopt / SCM)   [A5]
 *   L2_STORAGE        Storage bring-up strictly before GPU and disk-dependent users   [A4]
 *   L3_EARLY_SERVICES Early services (e.g. Video / KeyStore before launchd)           [A1]
 *   L4_PERIPHERALS    Board peripherals (Backlight, USB, Touch, Buttons, Sensors [A3],
 *                     Audio, Charging, BT, Wi-Fi, Power halt/restart)
 *   L5_POST_PERIPH    Post-peripheral staging (e.g. display preModLoad/postModLoad)
 *   L6_LATE_GPU       dagu_gpu_late_start strictly after every preModLoad             [A2]
 *
 * Design invariants:
 *   - Freestanding C/C++ compatible API (extern "C" exports, package/core/Common/types.h widths).
 *   - Zero IOKit dependency, zero heap allocation, zero static constructors (0 __mod_init_func).
 *   - Fixed .bss table (DAGU_INIT_MAX_ENTRIES = 64) guarded by a 1-byte TAS atomic spinlock
 *     so it works safely before IOWorkLoop exists (R4).
 *   - The lock is always released before invoking any hook callback so hooks may register
 *     further entries or query the table without deadlocking.
 *   - Each registered entry runs at most once, strictly ordered by (level, priority, reg_order).
 */
#ifndef DAGU_INIT_TABLE_H
#define DAGU_INIT_TABLE_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_INIT_MAX_ENTRIES 64u
#define DAGU_INIT_NAME_MAX    64u

#define DAGU_INIT_FLAG_NONE     0u
/* Entry callback may be NULL (for weak-imported optional modules); skipped cleanly at register. */
#define DAGU_INIT_FLAG_OPTIONAL (1u << 0)

#ifdef __cplusplus
enum DaguInitLevel : UINT32 {
#else
typedef enum DaguInitLevel {
#endif
    DAGU_INIT_L0_CORE           = 0,
    DAGU_INIT_L1_SOC            = 1,
    DAGU_INIT_L2_STORAGE        = 2,
    DAGU_INIT_L3_EARLY_SERVICES = 3,
    DAGU_INIT_L4_PERIPHERALS    = 4,
    DAGU_INIT_L5_POST_PERIPH    = 5,
    DAGU_INIT_L6_LATE_GPU       = 6,
    DAGU_INIT_LEVEL_COUNT       = 7
#ifdef __cplusplus
};
static_assert(sizeof(DaguInitLevel) == sizeof(UINT32), "DaguInitLevel ABI mismatch");
#else
} DaguInitLevel;
_Static_assert(sizeof(DaguInitLevel) == sizeof(UINT32), "DaguInitLevel ABI mismatch");
#endif

typedef VOID (*DaguInitFn)(VOID);

typedef struct DaguInitEntry {
    const CHAR8   *name;
    DaguInitLevel  level;
    UINT16         priority; /* lower runs first within the same level; ties preserve registration order */
    VOID         (*fn)(VOID);
    UINT32         flags;
} DaguInitEntry;

typedef struct DaguInitRecord {
    const CHAR8   *name;
    DaguInitLevel  level;
    UINT16         priority;
    UINT32         flags;
    UINT32         reg_order;
    BOOL           ran;
    UINT32         run_seq; /* 1-based monotonic execution sequence; 0 if not yet executed */
} DaguInitRecord;

/* Register one boot hook.
 * - Returns TRUE on success or idempotent re-registration (exact same name/level/priority/fn/flags).
 * - If fn == NULL and (flags & DAGU_INIT_FLAG_OPTIONAL) != 0 (and name is not already registered
 *   with a different hook), skips cleanly without consuming a table slot and returns TRUE.
 * - Returns FALSE on NULL/empty/overlong name, out-of-range level, NULL fn without OPTIONAL,
 *   conflicting duplicate name, or full table. */
BOOL dagu_init_register(const CHAR8 *name, DaguInitLevel level, UINT16 priority,
                        VOID (*fn)(VOID), UINT32 flags);

/* Bulk-register a static const table of DaguInitEntry descriptors without static constructors.
 * Returns TRUE if every entry succeeded (or was skipped as optional+NULL), FALSE on NULL entries
 * (when count > 0) or on the first rejected entry. */
BOOL dagu_init_register_table(const DaguInitEntry *entries, UINT32 count);

/* Run all pending entries at `level` in ascending (priority, reg_order) order.
 * Never executes any entry twice. Releases the internal lock while calling each hook.
 * Returns the number of entries executed during this call. */
UINT32 dagu_init_run_level(DaguInitLevel level);

/* Run levels `from_level..to_level` inclusive in strict ascending level order.
 * Returns the total number of entries executed across the range (0 on invalid/inverted range). */
UINT32 dagu_init_run_range(DaguInitLevel from_level, DaguInitLevel to_level);

/* Run all levels L0..L6 in strict order. Returns total entries executed. */
UINT32 dagu_init_run_all(VOID);

/* Number of active registered entries currently in the table. */
UINT32 dagu_init_entry_count(VOID);

/* Copy diagnostic metadata for entry `index` (0 .. entry_count-1) into `*out`. */
BOOL dagu_init_get_record(UINT32 index, DaguInitRecord *out);

/* Returns TRUE iff an entry with exact `name` is registered and has completed execution. */
BOOL dagu_init_has_run(const CHAR8 *name);

/* Human-readable static name for `level` ("L0_CORE".."L6_LATE_GPU", or "UNKNOWN"). */
const CHAR8 *dagu_init_level_name(DaguInitLevel level);

/* Clear all table state in .bss. Intended for host unit tests only. */
VOID dagu_init_reset_for_test(VOID);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_INIT_TABLE_H */
