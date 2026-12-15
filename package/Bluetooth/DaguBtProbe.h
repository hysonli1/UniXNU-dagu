/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M5 Bluetooth Phase A: the `dagu-bt` boot argument, the probe entry point and the `bt.*` console
 * family for dagu (Xiaomi Pad 5 Pro 12.4).
 *
 * Two exports, both plain C so the archive can be linked into the kernel without C++ mangling:
 *
 *   dagu_bt_probe_init()       reads `dagu-bt` (absent or 0 = off, which is the default on every
 *                              build that does not opt in) and, for 1, runs the Phase A probe:
 *                              map the three windows, vote the QUPv3 wrap0 fabric, bring SE6's
 *                              RCG up the way clk-rcg2 does (force-enable the root, program,
 *                              latch, release) and vote its branch,
 *                              verify the GENI firmware is the UART image, vote the module's five
 *                              RPMh rails, release `bt-reset` (TLMM GPIO 21, held low since before
 *                              the rail vote) and wait 160 ms, read the SW_CTRL strap (GPIO 124),
 *                              program SE6 (0x998000, GPIO 16-19 qup6) for 115200 8N1, send EDL_PATCH_VER_REQ `01 00 fc 01 19`
 *                              and then HCI_Reset, and
 *                              parse the answers. Idempotent and never fatal: every failure is a
 *                              logged outcome, the boot continues.
 *
 *   dagu_bt_handle_command()   the `bt.status` / `bt.probe` / `bt.phaseb` / `bt.irqtest` /
 *                              `bt.trace` / `bt.help` family, in the shape dagu_epss_handle_command()
 *                              and dagu_audio_handle_command() use: the console in package/UsbDagu
 *                              weak-imports it, so a build without this archive answers every
 *                              command it already owns.
 *
 * `bt.phaseb [slow]` is Phase B (DaguBtPhaseB.h): download htbtfw20.tlv + htnv20.bin into the
 * controller's RAM, carry the 3.2 Mbit/s switch, HCI_Reset, re-read the version and run a 3 s
 * passive BLE scan. It is **manual by construction** -- the boot call site never starts it -- and
 * it runs Phase A first if that has not happened yet. `slow` keeps the link at 115200 and is the
 * documented stop-loss when the rate switch does not take.
 *
 * `bt.irqtest [slow]` is Phase C-1's first step (DaguBtTransportCore.h + DaguBtIrqTransport.cpp):
 * it attaches SE6's GIC SPI 607 (INTID 639) as a real interrupt, sends HCI_Read_Local_Version and
 * HCI_Read_BD_ADDR, and requires both answers to arrive in the handler before printing
 * `irq spi=607 intid=639 count=... poll_fallback=0 ok=1`. Also console-only: a boot never leaves a
 * level-triggered line attached behind a command that has already returned.
 *
 * Wiring is deliberately NOT in this package: package/Bluetooth only ever links into a build whose board
 * glue calls dagu_bt_probe_init() and whose console weak-imports dagu_bt_handle_command(). Both
 * live in board.toml / package/UsbDagu/DaguUsbCdc.cpp, which this phase does not touch. Until
 * they are wired, `bt.probe` from the console still runs the whole sequence (the handler
 * initialises lazily), which is how the package can be exercised before the boot argument is
 * added.
 *
 * This header includes nothing but "types.h" so including it can never drag IOKit into a caller
 * that does not want it. DaguBtProbe.cpp needs package/Common/DebugUtil (v2) at link time for
 * LOG_*(TAG_BLUETOOTH, BT_CORE, ...).
 */
#ifndef DAGU_BT_PROBE_H
#define DAGU_BT_PROBE_H

#include "types.h"

/* The board boot argument, `dagu-bt`. 0/absent = the probe never touches the hardware (the
 * `bt.*` console family still answers from the recorded state); 1 = run Phase A at the boot call
 * site. There is deliberately no level 2: Phase B replaces the controller's RAM image and is
 * reached with `bt.phaseb` from the console, not from `dagu-bt`. A boot argument that reflashes
 * the controller on every power-on would make a Phase A failure indistinguishable from a Phase B
 * one, and the firmware blobs are optional build inputs besides. */
#define DAGU_BT_BOOTARG "dagu-bt"

/* `dagu-bt-reset`: 1/absent = assert the QCA bt-reset pulse, 0 = leave GPIO 21 alone and only
 * read SW_CTRL. Splitting this out is what lets a session re-run `bt.probe` on a controller that
 * is already running without resetting it out from under a previous HCI session. */
#define DAGU_BT_RESET_BOOTARG "dagu-bt-reset"

/* Idempotent: the probe runs at most once per boot from the boot call site. Returns after the
 * argument was parsed and, when it asks for Phase A, after the sequence completed one way or the
 * other. Never panics, never blocks on the controller past the documented timeouts. */
extern "C" VOID dagu_bt_probe_init(VOID);

/* Answers the `bt.*` family and returns true only for those, so the console's own dispatcher
 * keeps every other command. `emit` is the console's reply sink. */
extern "C" BOOL dagu_bt_handle_command(const CHAR8 *cmd, VOID (*emit)(VOID *ctx, const CHAR8 *str),
                                       VOID *ctx);

/* The `bt.trace` mouth of the *runtime* path (DaguBtSkywalk.cpp), as opposed to the probe's own
 * call sites: append one whole H4 frame to the same ring `bt.trace` reads.
 *
 * Why this exists: Phase A/B/C-1's frames were recorded where the probe sent and read them, but
 * once `bluetoothd` owns the line the exchange happens in the Skywalk half -- `skDrainTx()` writes
 * the stack's ACL packets and `skRxPump()` pops the controller's answers. None of that went
 * through the probe, so `bt.trace` showed a silent controller while the v84/v85 pairing attempts
 * were failing in exactly those frames. The transport calls this on both sides; the ring's
 * formatter (`bt.trace`) then shows TX/RX with the stack's own ACL traffic included.
 *
 * `tx` is 1 for host -> controller, 0 for controller -> host; `frame` is the complete H4 frame
 * (indicator first, same shape `daguBtHciRecordFrame()` takes) and `length` its whole length. A
 * frame taller than one ring slot is recorded truncated, never dropped (DaguBtHciTrace.h). Safe
 * from any thread: the ring's append lock serialises the probe, the RX pump and the TX drain. */
extern "C" VOID dagu_bt_trace_record(BOOL tx, const UINT8 *frame, UINT32 length);

#endif /* DAGU_BT_PROBE_H */
