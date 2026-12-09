// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC EPSS CPU-frequency driver for dagu (Xiaomi Pad 5 Pro 12.4).
//
// Two exports, both plain C so the archive can be linked into the kernel without C++ mangling:
//
//   dagu_epss_init()            maps the three EPSS windows, decodes the LUTs, records the boot
//                               index/clock of every cluster, and -- only when `dagu-epss` asks for
//                               it -- moves the clusters. It is idempotent and is called from
//                               dagu_power_halt_restart_init() (package/Power/DaguPlatformReset.cpp),
//                               the zero-constructor TU the board glue always runs.
//
//   dagu_epss_handle_command()  the `cpu.*` console family (cpu.help / cpu.freq / cpu.lut), in the
//                               same shape as dagu_sensors_handle_command and
//                               dagu_audio_handle_command: the console in package/UsbDagu weak-imports
//                               it, so a build without this archive still answers `help` unchanged.
//
// The decision half -- LUT decode, cap selection, the core_count reconcile, vote/restore -- lives in
// DaguEpssCore.h, which has no IOKit in it and is covered by package/Power/tests. This header only
// carries what the kernel side and the console have to agree on, and it deliberately includes
// nothing but "types.h" so including it can never drag IOKit into a caller that does not want it.
#ifndef DAGU_EPSS_H
#define DAGU_EPSS_H

#include "types.h"

// The boot argument, `dagu-epss` (board.toml pins it to 1 on this board). 0 = probe only: the three
// LUTs are decoded, every cluster's boot state is read and one log line reports them, and
// REG_PERF_STATE is never written. 1 = the conservative ceiling (the default), 2 = the balanced
// ceiling, 3 = the whole table (DaguEpssCore.h's DAGU_EPSS_MODE_*). Any other value falls back to 0.
#define DAGU_EPSS_BOOTARG "dagu-epss"

// Idempotent. Returns after the probe and, in modes 1..3, after the clusters were moved and verified.
extern "C" VOID dagu_epss_init(VOID);

// Answers the `cpu.help` / `cpu.freq` / `cpu.lut` family and returns true only for those, so the
// console's own dispatcher keeps every other command. `emit` is the console's reply sink.
extern "C" BOOL dagu_epss_handle_command(const CHAR8 *cmd,
                                         VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                         VOID *ctx);

#endif /* DAGU_EPSS_H */
