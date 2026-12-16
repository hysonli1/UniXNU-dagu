/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu Layer 0 decoupled console command family registry (Wave 4 W4-3).
 *
 * Replaces the hard-coded weak-import dispatch chain in package/drivers/Usb/DaguUsbCdc.cpp with a
 * fixed-capacity Layer 0 registry. Each subsystem registers its own command family
 * (`sensor.`, `audio.`, `cpu.`, `chg.`, `bt.`, `wifi.`, `video.`, `rtc.`, `mon.`, `hud.`,
 * `log.`, `trace.`, etc.) without UsbDagu needing to know about it.
 *
 * Prefix matching rules:
 *   - Leading ASCII spaces/tabs in `cmd` are skipped during prefix matching, while the original
 *     `cmd` pointer is passed verbatim to the matched handler.
 *   - `prefix` may be:
 *       1) NULL or "" : fallback/wildcard matcher tried in registration order after every
 *          prefix-matched family has declined the command.
 *       2) One or more comma-separated tokens (e.g. "sensor.", "log.,trace.", "log,replay"):
 *          - A token ending with '.' matches any trimmed command starting with that token.
 *          - A token not ending with '.' matches an exact token (the command equals the token
 *            or is followed by ASCII whitespace ' ' / '\t' / '\r' / '\n').
 *   - Longest matching prefix wins; ties break by registration order.
 *   - If a matched handler returns FALSE, dispatch falls through to the next best matching
 *     candidate, then to fallback matchers, and finally returns FALSE if unclaimed.
 *
 * Design invariants:
 *   - Freestanding C/C++ compatible API (extern "C" exports, package/core/Common/types.h widths).
 *   - Zero IOKit dependency, zero heap allocation, zero static constructors (0 __mod_init_func).
 *   - Fixed .bss capacity (DAGU_CMD_MAX_FAMILIES = 32) guarded by a 1-byte TAS atomic spinlock.
 *   - The lock is always released before invoking any handler or emit callback.
 */
#ifndef DAGU_CMD_REGISTRY_H
#define DAGU_CMD_REGISTRY_H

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

#define DAGU_CMD_MAX_FAMILIES 32u
#define DAGU_CMD_FAMILY_MAX   32u
#define DAGU_CMD_PREFIX_MAX   64u
#define DAGU_CMD_HELP_MAX     256u
#define DAGU_CMD_FEATURES_MAX 256u

typedef VOID (*DaguCmdEmitFn)(VOID *ctx, const CHAR8 *str);
typedef BOOL (*DaguCmdHandlerFn)(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx);

/* Register a command family.
 * - `family` and `handler` must be non-NULL (and `family` non-empty).
 * - `prefix` may be NULL/"" (fallback matcher), a single prefix/token, or comma-separated tokens.
 * - `help_line` and `features` are optional (NULL/"" omitted when emitting help/features).
 * - Idempotent if `family` is already registered with the exact same handler and prefix.
 * - Returns FALSE on invalid args, duplicate family with different handler/prefix, or full table. */
BOOL dagu_cmd_register(const CHAR8 *family, const CHAR8 *prefix, const CHAR8 *help_line,
                       const CHAR8 *features, DaguCmdHandlerFn handler);

/* Unregister a previously registered command family by exact name.
 * Returns TRUE if removed, FALSE if `family` is NULL/empty or not found. */
BOOL dagu_cmd_unregister(const CHAR8 *family);

/* Dispatch `cmd` to registered families (longest matching prefix first, then fallback matchers).
 * Skips leading spaces/tabs when matching prefixes, passes original `cmd` to each handler.
 * Returns TRUE on the first handler returning TRUE, FALSE if unclaimed. */
BOOL dagu_cmd_dispatch(const CHAR8 *cmd, DaguCmdEmitFn emit, VOID *ctx);

/* Number of currently registered command families. */
UINT32 dagu_cmd_count(VOID);

/* Emit each registered family's non-empty `help_line` in registration order (newline-terminated).
 * Lock is released before invoking `emit`. */
VOID dagu_cmd_emit_help(DaguCmdEmitFn emit, VOID *ctx);

/* Emit space-separated registered `features` tokens in registration order (no leading/trailing
 * whitespace). Lock is released before invoking `emit`. */
VOID dagu_cmd_emit_features(DaguCmdEmitFn emit, VOID *ctx);

/* Clear all registry state in .bss. Intended for host unit tests only. */
VOID dagu_cmd_reset_for_test(VOID);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_CMD_REGISTRY_H */
