// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only kernel telemetry snapshot interface for Xiaomi Pad 5 Pro 12.4 (dagu, SM8250-AC).
//
// Designed as a zero-allocation, non-blocking, fixed-width ABI so both the USB CDC debug
// console (Step 1: `stats` / `stats.on`) and future userland daemons (Step 2: `daguhud`
// via sysctl or IORegistry property) can consume the exact same snapshot structure.
#ifndef DAGU_MONITOR_H
#define DAGU_MONITOR_H

/* Board types (package/common/types.h). UINT32/UINT64 are the fixed-width types the ABI below
 * is defined in, and UINTN is size_t; the header stays C/C++ compatible on its own. */
#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DAGU_MONITOR_SNAPSHOT_VERSION 1u
#define DAGU_MONITOR_CPU_CLUSTERS     3u
#define DAGU_MONITOR_GPU_XO_HZ        19200000u

typedef struct DaguMonitorSnapshot {
    UINT32 version;               /* DAGU_MONITOR_SNAPSHOT_VERSION */
    UINT32 size;                  /* sizeof(DaguMonitorSnapshot) */
    UINT64 uptime_ms;             /* mach_absolute_time -> ms */
    UINT32 cpu_mhz[3];            /* cluster 0 (little), 1 (big), 2 (prime) MHz */
    UINT32 gpu_active;            /* 1 if GPU published & active, else 0 */
    UINT32 gpu_req_mhz;           /* requested GPU OPP frequency (MHz) */
    UINT32 gpu_fences;            /* monotonic GPU fence sequence counter */
    UINT64 gpu_busy_ticks;        /* GMU XOCLK_0 busy ticks (19.2 MHz) */
    UINT64 disp_copy;             /* display copy count */
    UINT64 disp_transfer;         /* display transfer count */
    UINT64 disp_retire;           /* display retirement count */
    UINT64 disp_vsync;            /* display delivered vsync count (event==1) */
    UINT32 disp_vsync_hz;         /* display nominal vsync rate (Hz) */
    UINT32 bl_val;                /* backlight current level */
    UINT32 bl_max;                /* backlight max level (2047) */
    UINT32 bl_stage;              /* backlight driver init stage */
    UINT64 disp_copy_us_last;     /* last display copy duration (us) */
    UINT64 disp_copy_us_total;    /* cumulative display copy duration (us) */
    UINT64 mem_free_pages;        /* vm_page_free_count */
    UINT64 mem_active_pages;      /* vm_page_active_count */
    UINT64 mem_inactive_pages;    /* vm_page_inactive_count */
    UINT64 mem_wire_pages;        /* vm_page_wire_count */
    UINT64 mem_speculative_pages; /* vm_page_speculative_count */
    UINT32 mem_page_size;         /* page_size in bytes */
    UINT32 reserved;              /* zero padding for 8-byte alignment */
} DaguMonitorSnapshot;

/* ABI red line: Step 2's `daguhud` consumes this exact layout, so the size is asserted here for
 * both languages and any field change is a break, not a refactor. */
#if defined(__cplusplus)
static_assert(sizeof(DaguMonitorSnapshot) == 160, "DaguMonitorSnapshot ABI is 160 bytes");
#else
_Static_assert(sizeof(DaguMonitorSnapshot) == 160, "DaguMonitorSnapshot ABI is 160 bytes");
#endif

/* Sample all available read-only kernel telemetry into *out.
 * 100% read-only, non-blocking, safe if any subsystem is uninitialized. */
void dagu_monitor_sample(DaguMonitorSnapshot *out);

/* Format a machine-parseable single line: "STATS v=1 up_ms=... ...\r\n".
 * Returns number of bytes written (excluding NUL), clamped to buf_len - 1. */
UINTN dagu_monitor_format_kv(const DaguMonitorSnapshot *snap, CHAR8 *buf, UINTN buf_len);

/* Format a human-readable one-line summary: "[usb] STATS: ...\r\n".
 * Returns number of bytes written (excluding NUL), clamped to buf_len - 1. */
UINTN dagu_monitor_format_summary(const DaguMonitorSnapshot *snap, CHAR8 *buf, UINTN buf_len);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_MONITOR_H */
