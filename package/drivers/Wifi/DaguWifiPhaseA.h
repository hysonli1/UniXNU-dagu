// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu QCA6390 Wi-Fi Phase A stop-loss probe (M5).
//
// Phase A answers exactly one question, and answers it without touching anything it cannot undo:
// "does PCIe0 power up, train its QMP PHY to L0 and let us read the QCA6390's config space?"
// Concretely the probe drives WLAN_EN/PERST#, powers pcie_0_gdsc plus the ten GCC branches,
// programs the vendor's 99-step PHY sequence, enables the LTSSM, waits (bounded) for L0, maps
// iATU region 0 onto bus 1/dev 0/fn 0 and reads config dwords 0, 2 and 11. The pass condition is
// config[0] == 0x110117CB -- vendor 0x17CB, device 0x1101.
//
// What it deliberately does NOT do: no SMMU programming (no stream table, no BDF->SID writes),
// no DMA, no BAR assignment, no MHI/BHI handshake. Those are Phase B's problem, and they are the
// ones with a rollback story to design first. On *any* failure the probe puts the endpoint back
// into reset (PERST# low, WLAN_EN low) and unmaps every window, so a dead Wi-Fi module can never
// hold the bus for the rest of the boot.
//
// Two entry points, same shape as package/Power's `cpu.*` family:
//
//   dagu_wifi_phase_a_init()             called from board glue; reads `dagu-wifi` and does
//                                        nothing at all unless it is 1 (the board default is
//                                        "no boot arg", i.e. off).
//   dagu_wifi_handle_command()           `wifi.help` / `wifi.status` / `wifi.probe`; the console
//                                        weak-imports it, so a build without this archive keeps
//                                        answering `help` unchanged. `wifi.probe` runs the same
//                                        probe once for a boot that came up with dagu-wifi=0 --
//                                        a bring-up experiment is a console command, not a
//                                        reflash (and the probe is idempotent: the second call
//                                        reports the first call's result instead of re-powering).
//
// Both halves share daguWifiPhaseARun(), which takes a DaguWifiHal (DaguWifiCore.h). The kernel
// binding below is only mappings and sleeps, which is why package/Wifi/tests can run the real
// sequence against a fake device model on the host.
#ifndef DAGU_WIFI_PHASE_A_H
#define DAGU_WIFI_PHASE_A_H

#include "types.h"

#include "DaguWifiCore.h"

// Boot argument `dagu-wifi`. 0 (default, and what an absent argument means) = probe only: nothing
// is powered, nothing is muxed, one DEBUG line. 1 = run Phase A once at init. Any other value is
// treated as 0, so a typo can never power a rail.
#define DAGU_WIFI_BOOTARG "dagu-wifi"

// Bounded sleeps/polls of the probe. They are stated here (not hidden in the .cpp) because they
// are part of the contract an operator reads off a failure line: PHY ready gets 500 x 100 us,
// L0 gets 1000 x 1 ms, the GDSC gets 500 x 100 us.
#define DAGU_WIFI_WLAN_EN_SETTLE_MS   150u
#define DAGU_WIFI_WLAN_EN_SETTLE2_MS  60u
#define DAGU_WIFI_GDSC_POLLS          500u
#define DAGU_WIFI_GDSC_POLL_US        100u
#define DAGU_WIFI_GPLL_POLLS          5000u
#define DAGU_WIFI_GPLL_POLL_US        10u
#define DAGU_WIFI_CLOCK_POLLS         200u
#define DAGU_WIFI_CLOCK_POLL_US       50u
#define DAGU_WIFI_RCG_POLLS           100u
#define DAGU_WIFI_BCR_PULSE_US        1000u
#define DAGU_WIFI_REFCLK_SETTLE_US    200u
#define DAGU_WIFI_PERST_PRERELEASE_MS 100u
#define DAGU_WIFI_PERST_RELEASE_US    1000u
#define DAGU_WIFI_LINK_POLLS          1000u
#define DAGU_WIFI_IATU_POLLS          10u
#define DAGU_WIFI_IATU_POLL_US        10u

// Executes Phase A through `hal` and records what it measured. Pure with respect to the OS: it
// only calls the HAL. Returns DAGU_WIFI_ERR_NONE (0) on success, a negative error otherwise,
// and always fills `out` (including the stage it reached). Safe to call once per boot; it does
// not check for that itself (the console glue owns the idempotence bit).
INT32 daguWifiPhaseARun(const DaguWifiHal *hal, DaguWifiPhaseAResult *out);

// Runs Phase A's one allowed attempt if the boot path has not run it yet (the console's `wifi.probe`
// and the stack's gate both need the same "once per boot" rule, so it lives here rather than being
// re-derived). Never powers anything when Phase A is already recorded; the record is the answer.
extern "C" VOID dagu_wifi_phase_a_init(VOID);
extern "C" VOID dagu_wifi_phase_a_init(VOID);

// The same attempt, without consulting the `dagu-wifi` word: a console command or the stack's gate
// needs Phase A run *now* on a boot whose hardware switch was 0. Idempotent like init().
extern "C" VOID dagu_wifi_phase_a_run_once(VOID);
// What one console line is, decided without touching anything. Kept as its own entry point (and
// out of the kernel-only half of the TU) because the token rules are exactly where a console
// parser breaks: package/Wifi/tests drives this with the raw lines a terminal sends, under ASan.
typedef enum DaguWifiCommandId {
    DAGU_WIFI_CMD_NOT_OURS = 0,  // not a `wifi.` line at all: the console keeps looking
    DAGU_WIFI_CMD_STATUS,
    DAGU_WIFI_CMD_PROBE,
    DAGU_WIFI_CMD_PHASEB,        // `wifi.phaseb [b1|b2]` -- never runs unless typed
    DAGU_WIFI_CMD_PHASEC,        // `wifi.phasec [1|2|3]` -- C-1 only, and never at boot
    DAGU_WIFI_CMD_PHASEC2,       // `wifi.phasec2` -- the QMI handover (Phase C-2), never at boot
    DAGU_WIFI_CMD_STACK,         // `wifi.stack [start|stop]` -- the ath11k runtime (DaguWifiStack)
    DAGU_WIFI_CMD_NET,           // `wifi.net` -- en0's own counters (DaguWifiNet)
    DAGU_WIFI_CMD_SCAN,          // `wifi.scan` -- one radio scan, then the BSS count
    DAGU_WIFI_CMD_HELP,
    DAGU_WIFI_CMD_UNKNOWN        // ours (`wifi.` family), but no such sub-command
} DaguWifiCommandId;

// Classifies the first token of a console line. Pure: no state, no output, no probe. The rules are
//   * the family token must be exactly `wifi.`; `wifi`, `wifiX`, `wi-fi` are not ours;
//   * the sub-command is the whole first token, so `wifi.status2` is unknown, not `wifi.status`;
//   * the token ends at a space, a tab, CR, LF or NUL, so a console that leaves the line's `\r\n`
//     on cannot change the answer.
extern "C" DaguWifiCommandId dagu_wifi_classify_command(const CHAR8 *cmd);

// The `wifi.*` console family. Returns true only for a command it answered.
extern "C" BOOL dagu_wifi_handle_command(const CHAR8 *cmd,
                                         VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                         VOID *ctx);

// Last Phase A record (never null; all-zero stages until something ran). For board glue that
// wants to react without parsing log text.
extern "C" const DaguWifiPhaseAResult *dagu_wifi_phase_a_status(VOID);

#endif /* DAGU_WIFI_PHASE_A_H */
