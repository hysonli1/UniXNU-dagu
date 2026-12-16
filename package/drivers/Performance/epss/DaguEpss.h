// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250-AC EPSS CPU-frequency driver for dagu (Xiaomi Pad 5 Pro 12.4).
//
// Two exports, both plain C so the archive can be linked into the kernel without C++ mangling:
//
//   dagu_epss_init()            maps the three EPSS windows, decodes the LUTs, records the boot
//                               index/clock of every cluster, publishes the per-core frequency and
//                               cluster nodes into HWMonitor, and -- only when `dagu-epss` asks for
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
// DaguEpssCore.h, which has no IOKit in it and is covered by package/Performance/epss/tests. This
// header carries what the kernel side, the console and the monitor have to agree on, and it
// deliberately includes nothing but "types.h" and "hwmonitor/HWMonitor.h" so including it can never
// drag IOKit into a caller that does not want it.
#ifndef DAGU_EPSS_H
#define DAGU_EPSS_H

#include "types.h"

#include "hwmonitor/HWMonitor.h"

// The boot argument, `dagu-epss` (board.toml pins it to 1 on this board). 0 = probe only: the three
// LUTs are decoded, every cluster's boot state is read and one log line reports them, and
// REG_PERF_STATE is never written. 1 = the conservative ceiling (the default), 2 = the balanced
// ceiling, 3 = the whole table (DaguEpssCore.h's DAGU_EPSS_MODE_*). Any other value falls back to 0.
#define DAGU_EPSS_BOOTARG "dagu-epss"

// SM8250 logical CPU count: the per-core monitor slots are cpu.0..cpu.7 whatever the cluster
// geometry is, exactly like /sys/devices/system/cpu/cpuN on Linux.
#define DAGU_EPSS_CPU_COUNT 8u

// Idempotent. Returns after the probe and, in modes 1..3, after the clusters were moved and verified.
extern "C" VOID dagu_epss_init(VOID);

// Answers the `cpu.help` / `cpu.freq` / `cpu.lut` family and returns true only for those, so the
// console's own dispatcher keeps every other command. `emit` is the console's reply sink.
extern "C" BOOL dagu_epss_handle_command(const CHAR8 *cmd,
                                         VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                         VOID *ctx);

// ---------------------------------------------------------------------------------------------
// HWMonitor publication.
//
// HWMonitor (package/Common/hwmonitor) is the one place consumers read telemetry from -- HUD, the
// USB console and the runtime sysctls all go through it -- so this driver exposes no getter of its
// own. It registers sixteen value slots once and then publishes into them:
//
//   cpu.<0..7>.freq_mhz   group "cpu", unit "MHz", HW_MON_U64, BASIC   that core's cluster MHz
//   cpu.<0..7>.domain     group "cpu", unit "",    HW_MON_U64, DETAIL  that core's EPSS cluster
//
// They are Push slots, not Pull callbacks: a read returns the value of the last publish instead of
// taking its own MMIO sample, which is what makes a frequency change visible to every reader at the
// instant the readback completes -- and what keeps a reader from touching a register window it does
// not own. The frequency slot is published on init and after every `cpu.freq`/mode/reset write; the
// domain slot is published on init and republished on each of those events (its detail mask is off
// by default, and a masked publish is a no-op, so this is what lets a mask raised after boot see the
// value at the next hardware event).
//
// Registration and publication live in this header rather than in DaguEpss.cpp so the host test runs
// the exact same code the kernel does: package/Performance/epss/tests links the real HwMonRegistry
// and checks the paths, units, levels, the core->cluster fan-out and the refresh after a switch.
// DaguEpss.cpp owns only the MMIO half and passes the topology in from DaguEpssCore.h, so nothing
// here decides which LUT row is safe.
//
// Zero allocation, zero static constructors, no global lock: the handle array is a POD the driver
// keeps in .bss and the registry's publish path is the lock-free SeqLock one.
typedef struct DaguEpssMonHandles {
    HwMonHandle freq[DAGU_EPSS_CPU_COUNT];
    HwMonHandle domain[DAGU_EPSS_CPU_COUNT];
} DaguEpssMonHandles;

// "cpu.<core>.<suffix>" into `buf`; the caller's buffer must hold at least 24 bytes. FALSE when the
// path does not fit, so a future core count cannot silently truncate a path and register the wrong
// node.
static inline BOOL daguEpssMonPath(CHAR8 *buf, UINTN cap, UINT32 core, const CHAR8 *suffix)
{
    if (buf == nullptr || suffix == nullptr || cap < 16u) {
        return false;
    }
    UINTN at = 0u;
    buf[at++] = 'c';
    buf[at++] = 'p';
    buf[at++] = 'u';
    buf[at++] = '.';
    if (core >= 10u) {
        if (core >= 100u) {
            return false;
        }
        buf[at++] = (CHAR8)('0' + (core / 10u) % 10u);
    }
    buf[at++] = (CHAR8)('0' + (core % 10u));
    buf[at++] = '.';
    for (const CHAR8 *p = suffix; *p != '\0'; p++) {
        if (at + 1u >= cap) {
            return false;
        }
        buf[at++] = *p;
    }
    buf[at] = '\0';
    return true;
}

// One value slot. `level` is HW_MON_LVL_BASIC / DETAIL; perms 0 means read-only in the registry.
// multi_writer: boot init and the console can both republish the same core (a `cpu.freq` issued
// while the board glue is still finishing), so the slot is registered for it rather than assuming a
// single caller. That is a per-slot writer lock inside the registry, not a global one.
static inline HwMonHandle daguEpssMonRegisterOne(const CHAR8 *path, const CHAR8 *unit, UINT32 level)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = "cpu";
    desc.unit = unit;
    desc.kind = HW_MON_U64;
    desc.level = level;
    desc.perms = 0u;
    desc.multi_writer = 1u;
    desc.write_fn = nullptr;
    desc.ctx = nullptr;
    return hw_mon_register_value(&desc);
}

// Register all sixteen slots. Idempotent by path (the registry keys on it), and the handles are
// stored in `handles` so publication never does a string lookup. FALSE when any slot was refused
// (table full); the refused entries stay HW_MON_INVALID_HANDLE and publishing to them is a no-op.
static inline BOOL daguEpssMonRegister(DaguEpssMonHandles *handles)
{
    if (handles == nullptr) {
        return false;
    }
    BOOL ok = true;
    CHAR8 path[24];
    for (UINT32 core = 0u; core < DAGU_EPSS_CPU_COUNT; core++) {
        handles->freq[core] = HW_MON_INVALID_HANDLE;
        handles->domain[core] = HW_MON_INVALID_HANDLE;

        if (!daguEpssMonPath(path, sizeof(path), core, "freq_mhz")) {
            ok = false;
            continue;
        }
        handles->freq[core] = daguEpssMonRegisterOne(path, "MHz", HW_MON_LVL_BASIC);
        if (handles->freq[core] == HW_MON_INVALID_HANDLE) {
            ok = false;
        }

        if (!daguEpssMonPath(path, sizeof(path), core, "domain")) {
            ok = false;
            continue;
        }
        handles->domain[core] = daguEpssMonRegisterOne(path, "", HW_MON_LVL_DETAIL);
        if (handles->domain[core] == HW_MON_INVALID_HANDLE) {
            ok = false;
        }
    }
    return ok;
}

// Publish one cluster's MHz to cores [firstCore, firstCore + coreCount). Returns how many slots
// accepted the value; a slot whose group mask is off counts as refused (the registry's rule), so a
// masked-out slot is not an error here.
static inline UINT32 daguEpssMonPublishRate(const DaguEpssMonHandles *handles, UINT32 firstCore,
                                            UINT32 coreCount, UINT64 mhz)
{
    if (handles == nullptr || coreCount == 0u) {
        return 0u;
    }
    UINT32 published = 0u;
    for (UINT32 core = firstCore; core < firstCore + coreCount && core < DAGU_EPSS_CPU_COUNT;
         core++) {
        const HwMonHandle handle = handles->freq[core];
        if (handle != HW_MON_INVALID_HANDLE && hw_mon_publish_u64(handle, mhz)) {
            published++;
        }
    }
    return published;
}

// Publish one cluster's EPSS index to cores [firstCore, firstCore + coreCount). DETAIL level, so a
// default-mask board stores nothing until the group mask is raised; see the note above.
static inline UINT32 daguEpssMonPublishDomain(const DaguEpssMonHandles *handles, UINT32 firstCore,
                                              UINT32 coreCount, UINT64 domain)
{
    if (handles == nullptr || coreCount == 0u) {
        return 0u;
    }
    UINT32 published = 0u;
    for (UINT32 core = firstCore; core < firstCore + coreCount && core < DAGU_EPSS_CPU_COUNT;
         core++) {
        const HwMonHandle handle = handles->domain[core];
        if (handle != HW_MON_INVALID_HANDLE && hw_mon_publish_u64(handle, domain)) {
            published++;
        }
    }
    return published;
}

#endif /* DAGU_EPSS_H */
