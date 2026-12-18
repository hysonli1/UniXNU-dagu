// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unified whole-machine thermal-control shell for dagu (Xiaomi Pad 6 Pro, SM8250-AC).
//
// The pure decision core lives in DaguThermalCore.h (weighted skin formula, Gold/Prime/GPU
// hysteresis ladders, TSENS hard-ceiling double insurance). This header is the kernel half:
// a 2 s poll entry point a governor can call, HWMonitor publication of the decided caps, and
// a lock-free snapshot for every other reader. No thread, timer or IOKit object is created
// here -- the caller owns the cadence (`dagu_thermal_poll_once` once per 2 s).
//
// HWMonitor contract (paths, group "perf", 4 slots -- no more, no less):
//
//   perf.vskin_mc       group "perf", unit "mC",  HW_MON_I64, BASIC   weighted skin mC
//   perf.cap.gold_mhz   group "perf", unit "MHz", HW_MON_U64, DETAIL  Gold (CPU4..6) cap
//   perf.cap.prime_mhz  group "perf", unit "MHz", HW_MON_U64, DETAIL  Prime (CPU7) cap
//   perf.cap.gpu_mhz    group "perf", unit "MHz", HW_MON_U64, DETAIL  GPU cap
//
// Inputs are read (never registered here) from the seven slots the sensor/power drivers own.
// The five weighted ones are the board's real NTC channels -- the FDT `thermal-sensors` /
// `io-channels` truth, not the die TSENS zones:
//
//   sensor.adc.skin           group "sensor", unit "mC",   HW_MON_I64, DETAIL  (cpu_therm, w109)
//   sensor.adc.wifi           group "sensor", unit "mC",   HW_MON_I64, DETAIL  (wifi_therm, w245)
//   sensor.adc.quiet          group "sensor", unit "mC",   HW_MON_I64, DETAIL  (quiet_therm, w34)
//   sensor.adc.chg_temp       group "sensor", unit "mC",   HW_MON_I64, DETAIL  (charger_therm0, w56)
//   power.battery.temp_deci_c group "power",  unit "0.1C", HW_MON_I64, BASIC   (battery, w550, x100 -> mC)
//
// and the two raw die zones, which feed ONLY the chip hard ceiling and never the weighted skin:
//
//   sensor.tsens.cpu          group "sensor", unit "mC",   HW_MON_I64, DETAIL  (CPU ceiling 78/85/93 C)
//   sensor.tsens.gpu          group "sensor", unit "mC",   HW_MON_I64, DETAIL  (GPU ceiling 82/88/93 C)
//
// sensor.tsens.wlan is deliberately no longer read for the skin. Wave 2-r2 on the device proved
// that feeding die temperatures (65.9 C cpu / 56.2 C wlan) into the board weights lifted a cold
// 28 C pack to vskin 39.36 C and pinned the GPU at 525 MHz before the skin was warm: cpu_therm is
// PM8150 0x4D and wifi_therm is PM8150L 0x4D in this board's FDT, so the weighted inputs must be
// the ADC5 NTC channels above.
//
// The "sensor" group defaults to BASIC, which keeps every DETAIL sensor slot unpublished;
// dagu_thermal_init() therefore opens DETAIL on that group (preserving any existing bits)
// because the thermal policy is a first-class consumer of those readings. The same init also
// opens DETAIL on the "perf" group (OR, never clobbering): the governor reads
// perf.cap.{gold,prime}_mhz through HWMonitor, and a DETAIL slot whose group mask is closed
// drops every publish silently, so the caps must be visible under the default mask.
//
// Zero static constructors: all state is POD in .bss, and DaguThermal.cpp adds no
// __mod_init_func slot. All logging uses Common/debug v2 under the existing TAG_CPU /
// CPU_FREQ tag.
#ifndef DAGU_THERMAL_H
#define DAGU_THERMAL_H

#include "types.h"

#include "DaguThermalCore.h"
#include "hwmonitor/HWMonitor.h"

// Compile-time switch for the GPU trigger set: 0 = default 38/42/46 C (avoids a cold-boot
// throttle at ~35 C), 1 = exact vendor 35/40/45 C (the core's strictStock switch).
#ifndef DAGU_THERMAL_STRICT_STOCK
#define DAGU_THERMAL_STRICT_STOCK 0
#endif

// Output slot paths.
#define DAGU_THERMAL_NODE_VSKIN      "perf.vskin_mc"
#define DAGU_THERMAL_NODE_GOLD_CAP   "perf.cap.gold_mhz"
#define DAGU_THERMAL_NODE_PRIME_CAP  "perf.cap.prime_mhz"
#define DAGU_THERMAL_NODE_GPU_CAP    "perf.cap.gpu_mhz"

// Input slot paths (owned by the sensor and power modules; read-only here).
// The five weighted board-NTC inputs (never the die zones) ...
#define DAGU_THERMAL_NODE_ADC_CPU      "sensor.adc.skin"
#define DAGU_THERMAL_NODE_ADC_WIFI     "sensor.adc.wifi"
#define DAGU_THERMAL_NODE_ADC_QUIET    "sensor.adc.quiet"
#define DAGU_THERMAL_NODE_ADC_CHG      "sensor.adc.chg_temp"
#define DAGU_THERMAL_NODE_BATT_TEMP    "power.battery.temp_deci_c"

// ... and the two die zones, which only ever drive the TSENS hard ceiling.
#define DAGU_THERMAL_NODE_SENSOR_CPU   "sensor.tsens.cpu"
#define DAGU_THERMAL_NODE_SENSOR_GPU   "sensor.tsens.gpu"

// Idempotent. Opens the module's debug mask (TAG_CPU::CPU_FREQ), raises DETAIL on the
// "sensor" and "perf" HWMonitor groups so the seven input slots and the four output caps can
// publish, and registers the four "perf" output slots (4 slots total). Registration failure is
// logged and tolerated: the policy still runs and dagu_thermal_get_caps() still answers.
extern "C" VOID dagu_thermal_init(VOID);

// One 2 s thermal sample: lock-free reads the seven HWMonitor inputs, runs dagu_thermal_step,
// publishes the four "perf" slots (a DETAIL slot masked off is a registry no-op) and
// atomically caches the caps. `out` may be null: the sample, publication and seqlock cache
// update still happen and only the `*out = caps` copy is skipped, so the 50 ms governor can
// trigger the 2 s refresh without reading the result. Returns FALSE (and clears a non-null
// `out`) only when another poll already owns the single-writer state machine.
// Serialised by a single-writer claim, so two concurrent callers can never corrupt the
// hysteresis state. Never touches hardware and never blocks.
extern "C" BOOL dagu_thermal_poll_once(DaguThermalCaps *out);

// Lock-free (seqlock) snapshot of the caps from the most recent successful poll. Returns
// TRUE only when a valid policy has been produced; before the first poll (or after a
// torn-read retry budget is exhausted) `out` is cleared and FALSE is returned.
extern "C" BOOL dagu_thermal_get_caps(DaguThermalCaps *out);

#endif /* DAGU_THERMAL_H */
