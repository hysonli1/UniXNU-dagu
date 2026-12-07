// SPDX-License-Identifier: BSD-2-Clause-Patent
// Monitor Step 2: Kernel-composited GOP scanout HUD overlay for Xiaomi Pad 5 Pro 12.4 (dagu).
//
// Consumes the frozen 160-byte DaguMonitorSnapshot ABI (DaguMonitor.h) directly, renders a
// compact 2-line integer-only bitmap HUD (no floating point, no heap allocation, no static
// constructors), and blits it onto the GOP scanout right after frame transfer.
#ifndef DAGU_HUD_H
#define DAGU_HUD_H

#include "DaguMonitor.h"
#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum DaguHudPos {
    DAGU_HUD_POS_TL = 0u,
    DAGU_HUD_POS_TR = 1u,
    DAGU_HUD_POS_BL = 2u,
    DAGU_HUD_POS_BR = 3u
} DaguHudPos;

typedef VOID (*DaguHudOutFn)(VOID *ctx, const CHAR8 *str);

/* Initialize HUD state from boot-args (`dagu-hud=1`, `dagu-hud-pos=0..3`) and
 * register CORE_MONITOR log mask (OR-merged). Safe to call multiple times. */
VOID dagu_hud_init(VOID);

VOID dagu_hud_set_enabled(UINT32 enabled);
UINT32 dagu_hud_is_enabled(VOID);

VOID dagu_hud_set_pos(UINT32 pos);
UINT32 dagu_hud_get_pos(VOID);

/* Record the active GOP framebuffer mapping so `hud.on` / `hud.pos` can immediately
 * paint the HUD onto an idle desktop without waiting for the next compositor swap. */
VOID dagu_hud_register_fb(volatile UINT8 *fb, UINT32 width, UINT32 height,
                          UINT32 stride, UINT64 len);

/* Per-frame hook called right after GOP scanout copy completes.
 * Fast-path when disabled is a single relaxed atomic load. */
VOID dagu_hud_on_frame(volatile UINT8 *fb, UINT32 width, UINT32 height,
                       UINT32 stride, UINT64 len);

/* Deterministic entry point (also used by host unit tests) that updates HUD metrics
 * from *snap and blits into the given BGRA8888 framebuffer if enabled. */
VOID dagu_hud_render_snapshot(const DaguMonitorSnapshot *snap, volatile UINT8 *fb,
                              UINT32 width, UINT32 height, UINT32 stride, UINT64 len);

/* Force an immediate sample + draw onto the last registered GOP framebuffer. */
VOID dagu_hud_force_draw(VOID);

/* Reset internal delta baseline (used by tests or after mode switch). */
VOID dagu_hud_reset_metrics(VOID);

/* USB CDC / console command handler for `hud.*` commands:
 *   hud.on | hud.off | hud.pos <tl|tr|bl|br> | hud.status | hud.help
 * Returns true if the command belonged to `hud.*`, false otherwise. */
bool dagu_hud_handle_command(const CHAR8 *raw, DaguHudOutFn out, VOID *ctx);

/* Query last computed integer telemetry metrics (for diagnostics & unit tests). */
VOID dagu_hud_get_last_metrics(UINT32 *fps10, UINT32 *copyMs10, UINT32 *gpuBusyPct,
                               UINT32 *freeMb, UINT32 *blPct);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_HUD_H */
