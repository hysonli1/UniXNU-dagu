// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC CPU DVFS governor driver for dagu (Xiaomi Pad 5 Pro 12.4).
//
// DaguCpuDvfsCore.h is the pure 50 ms policy state machine (host-tested, no IOKit). This header
// declares the kernel-side entry points DaguCpuDvfs.cpp exports:
//
//   dagu_cpu_dvfs_init()              idempotent; opens this module's debug mask, reads the three
//                                     clusters' current REG_DOMAIN_STATE frequencies, and starts the
//                                     50 ms kernel thread only when EPSS boots in mode 4
//                                     (DAGU_CPU_DVFS_DYNAMIC_MODE). Other modes stay on standby.
//   dagu_cpu_dvfs_set_enabled()       runtime hot start/stop: `cpu.freq mode 4` enables the
//                                     governor, `cpu.freq mode 1/2/3` disables it. Disabling stops
//                                     all frequency writes; the worker exits and is recreated on
//                                     the next enable.
//   dagu_cpu_dvfs_is_enabled()        whether the governor is currently controlling frequencies.
//   dagu_cpu_dvfs_format_status()     ready-to-print status text for `cpu.freq` / `perf.status`:
//                                     run state, ticks, writes, touchBoostHits, thermal validity
//                                     and effective caps, and per-cluster request vs the actual
//                                     REG_DOMAIN_STATE readback.
//
// Zero static constructors: every piece of runtime state is a POD in DaguCpuDvfs.cpp's .bss.
#ifndef DAGU_CPU_DVFS_H
#define DAGU_CPU_DVFS_H

#include "types.h"
#include "DaguCpuDvfsCore.h"

// EPSS mode that means "the external 50 ms governor owns the three domains". Modes 0..3 keep
// EPSS's fixed cap / read-only behaviour; the EPSS command handler and DaguEpss.cpp agree on this
// value (w2-perf-wire wires mode 4 into cpu.freq / the EPSS init path).
#define DAGU_CPU_DVFS_DYNAMIC_MODE 4u

// Recommended buffer size for dagu_cpu_dvfs_format_status(); the function always NUL-terminates
// and never writes past cap.
#define DAGU_CPU_DVFS_STATUS_CAP 384u

#ifdef __cplusplus
extern "C" {
#endif

VOID dagu_cpu_dvfs_init(VOID);
VOID dagu_cpu_dvfs_set_enabled(BOOL enabled);
BOOL dagu_cpu_dvfs_is_enabled(VOID);
VOID dagu_cpu_dvfs_format_status(CHAR8 *buf, UINTN cap);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_CPU_DVFS_H */
