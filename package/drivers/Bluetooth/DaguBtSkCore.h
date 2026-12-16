/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M5 Bluetooth Phase C-1, second step: the pure half of the Skywalk `kern_ctl` that carries
 * stock `bluetoothd` to the SE6 UART.
 *
 * Phase A/B own the wire (probe, firmware, 3.2 Mbit/s, BLE scan) and `DaguBtTransportCore.h` owns
 * SE6's interrupt. What is still missing for Phase C-1 is the *mouth* the iPadOS stack opens:
 * `bluetoothd` does not talk to a driver, it opens a control socket named
 * `com.apple.uart.sk.bluetooth`, sets a channel spec on it, sets a termios, and then moves bytes
 * through a kernel-pipe nexus. Every one of those steps is a byte-exact contract with an Apple
 * binary we do not rebuild (design doc §1.3, §1.4), so none of it may be "improved":
 *
 *   - the ctl name, the kpipe provider name, the five `struct kern_ctl_reg` option numbers and
 *     their arguments, the 8192-byte FIFO, the 3,200,000 line rate, and the three `kern.qbt_*`
 *     sysctl names are copied verbatim from
 *     `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fBtTransport.c:22`,
 *     `:25`, `:314-345`, `:356`, `:442-540`, `:618`;
 *   - `kern.qbt_power_on` in particular is called by `bt/BlueTool.c:23` with
 *     `sysctlbyname()`, i.e. the *name* is the ABI: a rename is a silent "Bluetooth off".
 *
 * What can be decided without a kernel, and therefore lives here:
 *
 *   1. the names and the option numbers, plus the `_IOR`/`_IOW` field split so a transposed size
 *      or number is a test failure instead of a `bluetoothd` that never connects;
 *   2. the termios predicate `bt_sk_setopt` applies (8N1, no PARENB, RTS/CTS, exact baud) and the
 *      default line the transport installs before a client touches it;
 *   3. the four-state power machine (`IDLE -> POWERING -> RUNNING -> STOPPING`) with its legal
 *      edges -- the reference keeps this as three booleans (`connected`/`creating`/`closing`) and
 *      an `int boot`, which is exactly the sort of state that strands a boot when a step fails;
 *   4. the single client slot: one `bluetoothd` connects, and a second one is refused rather than
 *      silently sharing the FIFO (the reference allows one nexus and returns EBUSY while it is
 *      being built, `:443-470`);
 *   5. the counters C-1's acceptance reads (`ctl_connects`/`tx_pkts`/`rx_pkts`/`tx_bytes`/
 *      `rx_bytes`/`drops`/`power_ops`) plus the two ISR-ring numbers the same line reports
 *      (`irq_drops`/`masked`), and the `bt.sk` status line;
 *   6. declarations (only) of the kernel half in `DaguBtSkywalk.cpp`.
 *
 * Everything here is `static inline` with `types.h` types and nothing else, as `AGENTS.md` §3.1
 * requires: `package/Bluetooth/tests/` compiles this header on the host with
 * `-Wall -Wextra -Werror` plus ASan/UBSan, and the kernel half links the same bodies, so the
 * option decoding a boot depends on is the decoding the tests pin. No IOKit, no XNU, no libkern
 * type appears below -- even `uuid_t` is only ever counted as 16 bytes.
 */
#ifndef DAGU_BT_SK_CORE_H
#define DAGU_BT_SK_CORE_H

#include "types.h"

/* ---------------------------------------------------------------------------------------------
 * 1. Names that are ABI, not labels.
 *
 * `kern_ctl_reg.ctl_name` is `char[MAX_KCTL_NAME]` (96 bytes in XNU), so the sizes below are the
 * capacity of the arrays the kernel half will fill, not arbitrary limits.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SK_CTL_NAME   "com.apple.uart.sk.bluetooth"
#define DAGU_BT_SK_KPIPE_NAME "com.apple.kpipe.uart.bluetooth"

#define DAGU_BT_SK_CTL_NAME_MAX   96u  /* MAX_KCTL_NAME */
#define DAGU_BT_SK_KPIPE_NAME_MAX 64u  /* struct kern_pbufpool_init.kbi_name */
#define DAGU_BT_SK_UUID_BYTES     16u  /* sizeof(uuid_t); never included, only counted */

/* Boot argument, `0` by default: with it off the archive is built but the transport stays idle and
 * Phase B's on-demand `bt.phaseb` is the only path, which is C-1's documented rollback (design §3
 * C-1 "回退" and §5.2 gate G1).
 */
#define DAGU_BT_SK_BOOTARG         "dagu-bt-sk"
#define DAGU_BT_SK_BOOTARG_DEFAULT 0u

/* The three names `BlueTool` looks up by string (`bt/BlueTool.c:23`, `:32`, `:63`). The node and
 * leaf are split because the kernel half must pass them to `SYSCTL_PROC(_kern, OID_AUTO, ...)`,
 * while a reader must see the full dotted name.
 */
#define DAGU_BT_SK_SYSCTL_BOOT       "kern.qbt_boot"
#define DAGU_BT_SK_SYSCTL_FIRMWARE   "kern.qbt_firmware"
#define DAGU_BT_SK_SYSCTL_POWER_ON   "kern.qbt_power_on"
#define DAGU_BT_SK_SYSCTL_NODE       "kern"
#define DAGU_BT_SK_SYSCTL_BOOT_LEAF     "qbt_boot"
#define DAGU_BT_SK_SYSCTL_FIRMWARE_LEAF "qbt_firmware"
#define DAGU_BT_SK_SYSCTL_POWER_ON_LEAF "qbt_power_on"

/* `kern.qbt_boot`'s three value classes (reference `:552`, `:113-155`): -1 while the bring-up is
 * still pending, 0 once the controller answers, and an errno when it failed. `bt_sk_io_status()`
 * returns EAGAIN for the first and the errno for the last, which is what `bluetoothd` retries on.
 */
#define DAGU_BT_SK_BOOT_PENDING (-1)
#define DAGU_BT_SK_BOOT_READY   0
#define DAGU_BT_SK_FIRMWARE_MAX 64u /* struct bt_sk.firmware[64] */

/* The identity userland looks up before it will show a controller at all (§9.1). A RUNNING
 * transport is not enough: the settings UI enumerates an `IOService` named "bluetooth" and reads
 * its `device_type`, while `BlueTool` and the address path read `/chosen`. Every spelling below is
 * the reference's (`refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fWcnProbe.cpp
 * :2099-2152`), and is ABI rather than a label: a rename is a controller that never appears.
 */
#define DAGU_BT_SK_SERVICE_NAME       "bluetooth" /* IOService name; `device_type` is the same */
#define DAGU_BT_SK_DEVICE_TYPE        "bluetooth"
#define DAGU_BT_SK_TRANSPORT_ENCODING 1u          /* `transport-encoding`: UART */
/* `transport-speed` is deliberately not repeated: the service advertises the same 3.2 Mbit/s the
 * transport runs, so it uses DAGU_BT_SK_BAUD_DEFAULT (§2) and cannot drift from the line rate. */

#define DAGU_BT_SK_CHIP_ID_PROPERTY "unique-chip-id"          /* /chosen -- the address seed */
#define DAGU_BT_SK_CHOSEN_MAC       "mac-address-bluetooth0"  /* /chosen <- the address */
#define DAGU_BT_SK_DT_NODE          "/arm-io/bluetooth"
#define DAGU_BT_SK_DT_NODE_MAC      "local-mac-address"        /* the DT node <- the address */
#define DAGU_BT_SK_MAC_BYTES        6u /* one Ethernet/Bluetooth BD_ADDR */

/* ---------------------------------------------------------------------------------------------
 * 2. The data plane's fixed sizes.
 *
 * 8192 is `BT_SK_FIFO` (`:22`) and is *shared* with the nexus slot size in practice: the default
 * spec below is 2048 x 16 TX x 16 RX, and the FIFO only has to absorb the burst between two
 * `kern_channel_notify()` wake-ups at 3.2 Mbit/s.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SK_FIFO         8192u
#define DAGU_BT_SK_BAUD_DEFAULT 3200000u /* `:25`, `bt_sk_speed` */

#define DAGU_BT_SK_SLOT_BUF_MIN 1u
#define DAGU_BT_SK_SLOT_BUF_MAX 4096u  /* `:456` rejects spec[0] > 4096 */
#define DAGU_BT_SK_SLOTS_MIN    1u
#define DAGU_BT_SK_SLOTS_MAX    512u   /* `:456` rejects `spec[i] - 1 >= 512`, so 1..512 */

/* The spec the transport advertises before `bluetoothd` sends its own (`:64-65`). It is also what
 * a refused/incomplete setopt leaves in place, so a reader always has a coherent answer.
 */
#define DAGU_BT_SK_SPEC_BUF_DEFAULT  2048u
#define DAGU_BT_SK_SPEC_TX_DEFAULT   16u
#define DAGU_BT_SK_SPEC_RX_DEFAULT   16u

/* A power request is waited on for 30 s in the reference (`:545`, `:582`); the kernel half blocks
 * on a wakeup until then, so the timeout is part of the contract a caller sees as EWOULDBLOCK.
 */
#define DAGU_BT_SK_POWER_TIMEOUT_S 30u

/* The option numbers, taken from the reference verbatim. They are `_IOW`/`_IOR`-encoded, and the
 * encoding is what makes them impossible to guess: `0x800c5414` is direction=IN, size=12,
 * group='T', number=0x14. `bluetoothd` sends these numbers, not the symbolic constants, so a
 * single wrong nibble means `kern_ctl` answers ENOPROTOOPT and the stack never connects.
 *
 *   0x800c5414  IOAOSSKYSETCHANNELSPEC  in,  12 bytes  (`:444`, `:616`)
 *   0x80487414  TIOCSETA                in,  72 bytes  (`:488`)
 *   0x400c5413  channel spec            out, 12 bytes  (`:512`)
 *   0x40105412  nexus UUID              out, 16 bytes  (`:517`)
 *   0x40487413  TIOCGETA                out, 72 bytes  (`:525`)
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SK_OPT_SET_CHANNEL_SPEC 0x800c5414u
#define DAGU_BT_SK_OPT_SET_TERMIOS      0x80487414u
#define DAGU_BT_SK_OPT_GET_CHANNEL_SPEC 0x400c5413u
#define DAGU_BT_SK_OPT_GET_NEXUS_UUID   0x40105412u
#define DAGU_BT_SK_OPT_GET_TERMIOS      0x40487413u

#define DAGU_BT_SK_IOC_DIR_IN      0x80000000u
#define DAGU_BT_SK_IOC_DIR_OUT     0x40000000u
#define DAGU_BT_SK_IOC_DIR_MASKED  0xc0000000u
#define DAGU_BT_SK_IOC_SIZE_MASK   0x3fff0000u
#define DAGU_BT_SK_IOC_SIZE_SHIFT  16u
#define DAGU_BT_SK_IOC_GROUP_MASK  0x0000ff00u
#define DAGU_BT_SK_IOC_GROUP_SHIFT 8u
#define DAGU_BT_SK_IOC_NUM_MASK    0x000000ffu

/* Two groups, and the split is not cosmetic: the three IOAOSSKY* options are Apple's own and use
 * 'T' (0x54), while TIOCSETA/TIOCGETA are the BSD tty options and use 't' (0x74). A decoder that
 * assumed one group for all five would reject the two the stack uses to set the line.
 */
#define DAGU_BT_SK_IOC_GROUP_SKYWALK 0x54u /* 'T' */
#define DAGU_BT_SK_IOC_GROUP_TTY     0x74u /* 't' */

/* The argument sizes the same five options declare, spelled out because a mismatch is the bug the
 * reference's `if (len != 12) return EINVAL;` guards (`:445`).
 */
#define DAGU_BT_SK_SPEC_BYTES    12u
#define DAGU_BT_SK_UUID_OPT_BYTES 16u
#define DAGU_BT_SK_TERMIOS_BYTES  72u

/* ---------------------------------------------------------------------------------------------
 * 3. The line the stack sets: 8N1, no parity, RTS/CTS, exactly 3.2 Mbit/s.
 *
 * `bt_sk_setopt` accepts TIOCSETA only when all three of these hold (`:493-497`):
 *   (cflag & (CSIZE | CSTOPB | PARENB)) == CS8     -- 8 data bits, one stop bit, no parity
 *   (cflag & (CCTS_OFLOW | CRTS_IFLOW)) == both     -- hardware flow control on both directions
 *   ispeed == ospeed == 3200000
 * The masks are copied as literals with their names, because a reader who trusts only the name
 * `0x1000` would think it is CREAD; on Darwin it is PARENB. CREAD (0x800) is *not* checked and is
 * set by the transport's own default line.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SK_CFLAG_CSIZE      0x00000300u
#define DAGU_BT_SK_CFLAG_CS8        0x00000300u
#define DAGU_BT_SK_CFLAG_CSTOPB     0x00000400u
#define DAGU_BT_SK_CFLAG_CREAD      0x00000800u
#define DAGU_BT_SK_CFLAG_PARENB     0x00001000u
#define DAGU_BT_SK_CFLAG_PARODD     0x00002000u
#define DAGU_BT_SK_CFLAG_HUPCL      0x00004000u
#define DAGU_BT_SK_CFLAG_CLOCAL     0x00008000u
#define DAGU_BT_SK_CFLAG_CCTS_OFLOW 0x00010000u
#define DAGU_BT_SK_CFLAG_CRTS_IFLOW 0x00020000u

#define DAGU_BT_SK_CFLAG_SHAPE     (DAGU_BT_SK_CFLAG_CSIZE | DAGU_BT_SK_CFLAG_CSTOPB | DAGU_BT_SK_CFLAG_PARENB)
#define DAGU_BT_SK_CFLAG_FLOW      (DAGU_BT_SK_CFLAG_CCTS_OFLOW | DAGU_BT_SK_CFLAG_CRTS_IFLOW)

/* `:73-77`: 8N1, receiver on, no modem control, RTS/CTS. Speed is filled per call. */
#define DAGU_BT_SK_CFLAG_DEFAULT \
    (DAGU_BT_SK_CFLAG_CS8 | DAGU_BT_SK_CFLAG_CREAD | DAGU_BT_SK_CFLAG_CLOCAL | \
     DAGU_BT_SK_CFLAG_CCTS_OFLOW | DAGU_BT_SK_CFLAG_CRTS_IFLOW)

#define DAGU_BT_SK_CC_BYTES 20u /* c_cc[20] */

/* The 72-byte `struct termios` the option carries. Spelled out here so the host test can build one
 * and the kernel half can `static_assert` its own `bt_termios64` against this size (as
 * `DaguBtIrqTransport.cpp` does for the GENI bits): 4 x 8 + 20 + pad 4 + 2 x 8 = 72.
 */
struct DaguBtSkTermios {
    UINT64 c_iflag;
    UINT64 c_oflag;
    UINT64 c_cflag;
    UINT64 c_lflag;
    UINT8  c_cc[DAGU_BT_SK_CC_BYTES];
    UINT32 pad; /* the compiler's own padding after c_cc, made explicit */
    UINT64 c_ispeed;
    UINT64 c_ospeed;
};
static_assert(sizeof(struct DaguBtSkTermios) == DAGU_BT_SK_TERMIOS_BYTES,
              "the option is 72 bytes; a 64-byte termios would desynchronise TIOCSETA");
static_assert(__builtin_offsetof(struct DaguBtSkTermios, c_ispeed) == 56u,
              "c_ispeed sits at 56: the two speeds are what bt_sk_setopt compares");

/* ---------------------------------------------------------------------------------------------
 * 4. The power machine: IDLE -> POWERING -> RUNNING -> STOPPING -> IDLE.
 *
 * Named states instead of the reference's `connected`/`creating`/`closing`/`boot` quartet: with
 * booleans, "power was requested" and "power succeeded" are the same bit, and a failed request
 * leaves the transport looking connected. The four states below are the only places C-1 can be
 * in, and every transition is one event. Illegal events are refused and change nothing, so a
 * double `kern.qbt_power_on` cannot start two power sequences (`:585` returns EBUSY today).
 * ------------------------------------------------------------------------------------------- */
enum DaguBtSkState : UINT32 {
    DAGU_BT_SK_STATE_IDLE = 0,     /* nothing powered, no client can reach the controller */
    DAGU_BT_SK_STATE_POWERING = 1, /* the rail sequence / firmware hand-off is in flight */
    DAGU_BT_SK_STATE_RUNNING = 2,  /* controller answers; `bluetoothd` may move bytes */
    DAGU_BT_SK_STATE_STOPPING = 3, /* draining, then back to IDLE */
    DAGU_BT_SK_STATE_COUNT = 4,
};

enum DaguBtSkEvent : UINT32 {
    DAGU_BT_SK_EVENT_POWER_REQ = 0,  /* kern.qbt_power_on, or the first uart.sk connect */
    DAGU_BT_SK_EVENT_POWER_OK = 1,   /* the backend reported success */
    DAGU_BT_SK_EVENT_POWER_FAIL = 2, /* the backend reported an errno */
    DAGU_BT_SK_EVENT_STOP_REQ = 3,   /* detach / boot-arg off / an unrecoverable error */
    DAGU_BT_SK_EVENT_STOP_DONE = 4,  /* the drain finished */
    DAGU_BT_SK_EVENT_COUNT = 5,
};

#define DAGU_BT_SK_EDGE_NONE 0xffu

static inline BOOL daguBtSkStateValid(UINT32 state)
{
    return state < DAGU_BT_SK_STATE_COUNT;
}

/* [state][event] -> next state, or DAGU_BT_SK_EDGE_NONE when the event is not legal there.
 * An unknown state or event is "none" as well, so a corrupt `state` can only refuse events.
 *
 * Two edges deserve a word:
 *   IDLE + STOP_REQ -> IDLE      -- stopping an idle transport is a no-op, not a failure: every
 *                                   rollback path and every failed init calls it unconditionally.
 *   POWERING + STOP_REQ          -- a power sequence that is going to fail anyway (no rails, no
 *                                   interrupt) must be cancellable, else a boot that lost the
 *                                   wager stays POWERING forever and the gate in §5.2 can never
 *                                   report it.
 *
 * The table is local to this function on purpose: a namespace-scope `static const` array in a
 * header is a separate object in every translation unit that includes the header, and a TU that
 * only wants the formatter would warn about a table it never reads (-Wall -Werror on the host).
 */
static inline UINT32 daguBtSkNextState(UINT32 state, UINT32 event)
{
    static const UINT8 kTransitions[DAGU_BT_SK_STATE_COUNT][DAGU_BT_SK_EVENT_COUNT] = {
        /*                POWER_REQ                  POWER_OK                   POWER_FAIL                 STOP_REQ                   STOP_DONE */
        /* IDLE */     { DAGU_BT_SK_STATE_POWERING, DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_STATE_IDLE,     DAGU_BT_SK_EDGE_NONE },
        /* POWERING */ { DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_STATE_RUNNING,  DAGU_BT_SK_STATE_IDLE,     DAGU_BT_SK_STATE_STOPPING, DAGU_BT_SK_EDGE_NONE },
        /* RUNNING */  { DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_STATE_STOPPING, DAGU_BT_SK_EDGE_NONE },
        /* STOPPING */ { DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_EDGE_NONE,      DAGU_BT_SK_STATE_IDLE },
    };
    if (!daguBtSkStateValid(state) || event >= DAGU_BT_SK_EVENT_COUNT) {
        return DAGU_BT_SK_EDGE_NONE;
    }
    return kTransitions[state][event];
}

/* One step of the machine. Returns TRUE and advances `*state` only for a legal edge; an illegal
 * event returns FALSE and leaves `*state` untouched (a null `state` is FALSE as well).
 */
static inline BOOL daguBtSkTransit(UINT32 *state, UINT32 event)
{
    if (state == nullptr) {
        return false;
    }
    const UINT32 next = daguBtSkNextState(*state, event);
    if (next == DAGU_BT_SK_EDGE_NONE) {
        return false;
    }
    *state = next;
    return true;
}

static inline const CHAR8 *daguBtSkStateName(UINT32 state)
{
    switch (state) {
    case DAGU_BT_SK_STATE_IDLE:     return "idle";
    case DAGU_BT_SK_STATE_POWERING: return "powering";
    case DAGU_BT_SK_STATE_RUNNING:  return "running";
    case DAGU_BT_SK_STATE_STOPPING: return "stopping";
    default:                        return "invalid";
    }
}

static inline const CHAR8 *daguBtSkEventName(UINT32 event)
{
    switch (event) {
    case DAGU_BT_SK_EVENT_POWER_REQ:  return "power-req";
    case DAGU_BT_SK_EVENT_POWER_OK:   return "power-ok";
    case DAGU_BT_SK_EVENT_POWER_FAIL: return "power-fail";
    case DAGU_BT_SK_EVENT_STOP_REQ:   return "stop-req";
    case DAGU_BT_SK_EVENT_STOP_DONE:  return "stop-done";
    default:                          return "invalid";
    }
}

/* ---------------------------------------------------------------------------------------------
 * 5. The channel spec `bluetoothd` passes as the only argument of IOAOSSKYSETCHANNELSPEC.
 *
 * The validation is the reference's, restated as one predicate so the host test can drive it and
 * the kernel half cannot drift (`:455-458`): a power-of-two slot buffer no larger than 4096, and
 * 1..512 slots in each direction. A non-power-of-two buffer is not a style preference -- the
 * nexus pbufpool sizes quanta from it.
 * ------------------------------------------------------------------------------------------- */
static inline BOOL daguBtSkSpecValid(const UINT32 spec[3])
{
    if (spec == nullptr) {
        return false;
    }
    if (spec[0] < DAGU_BT_SK_SLOT_BUF_MIN || spec[0] > DAGU_BT_SK_SLOT_BUF_MAX) {
        return false;
    }
    if ((spec[0] & (spec[0] - 1u)) != 0u) {
        return false; /* not a power of two */
    }
    for (UINT32 i = 1u; i < 3u; i++) {
        if (spec[i] < DAGU_BT_SK_SLOTS_MIN || spec[i] > DAGU_BT_SK_SLOTS_MAX) {
            return false;
        }
    }
    return true;
}

/* Fills the default spec (`:64-65`). Also the value a disconnect restores. */
static inline VOID daguBtSkSpecDefault(UINT32 spec[3])
{
    if (spec == nullptr) {
        return;
    }
    spec[0] = DAGU_BT_SK_SPEC_BUF_DEFAULT;
    spec[1] = DAGU_BT_SK_SPEC_TX_DEFAULT;
    spec[2] = DAGU_BT_SK_SPEC_RX_DEFAULT;
}

/* ---------------------------------------------------------------------------------------------
 * 6. Option-number decoding.
 *
 * `bt_sk_setopt`/`bt_sk_getopt` compare the raw `int opt`, so the encoding is the contract. These
 * four helpers exist so the test can assert every field of every option instead of restating the
 * same magic numbers twice.
 * ------------------------------------------------------------------------------------------- */
static inline UINT32 daguBtSkOptDirection(UINT32 opt)
{
    return opt & DAGU_BT_SK_IOC_DIR_MASKED;
}

static inline UINT32 daguBtSkOptSize(UINT32 opt)
{
    return (opt & DAGU_BT_SK_IOC_SIZE_MASK) >> DAGU_BT_SK_IOC_SIZE_SHIFT;
}

static inline UINT32 daguBtSkOptGroup(UINT32 opt)
{
    return (opt & DAGU_BT_SK_IOC_GROUP_MASK) >> DAGU_BT_SK_IOC_GROUP_SHIFT;
}

static inline UINT32 daguBtSkOptNumber(UINT32 opt)
{
    return opt & DAGU_BT_SK_IOC_NUM_MASK;
}

/* TRUE when `opt` carries a 12-byte in-argument: the channel spec, and nothing else. This is the
 * one setopt branch that allocates a nexus, so it is spelled as its own predicate.
 */
static inline BOOL daguBtSkOptIsSetChannelSpec(UINT32 opt)
{
    return opt == DAGU_BT_SK_OPT_SET_CHANNEL_SPEC;
}

/* ---------------------------------------------------------------------------------------------
 * 7. Line setup.
 * ------------------------------------------------------------------------------------------- */
static inline VOID daguBtSkTermiosDefault(DaguBtSkTermios *t, UINT32 baud)
{
    if (t == nullptr) {
        return;
    }
    for (UINT32 i = 0u; i < sizeof(*t); i++) {
        ((UINT8 *)t)[i] = 0u;
    }
    t->c_cflag = DAGU_BT_SK_CFLAG_DEFAULT;
    t->c_ispeed = baud;
    t->c_ospeed = baud;
}

/* The `bt_sk_setopt` TIOCSETA acceptance test (`:493-497`). A null termios is never accepted, and
 * a zero baud is refused here rather than compared: `daguBtSkTermiosDefault()` can be called with
 * a bogus rate by a caller that never read `DAGU_BT_SK_BAUD_DEFAULT`, and 0 == 0 would "accept".
 */
static inline BOOL daguBtSkTermiosAccepted(const DaguBtSkTermios *t, UINT32 baud)
{
    if (t == nullptr || baud == 0u) {
        return false;
    }
    if ((t->c_cflag & DAGU_BT_SK_CFLAG_SHAPE) != DAGU_BT_SK_CFLAG_CS8) {
        return false; /* not 8N1: a different CSIZE / two stop bits / parity */
    }
    if ((t->c_cflag & DAGU_BT_SK_CFLAG_FLOW) != DAGU_BT_SK_CFLAG_FLOW) {
        return false; /* RTS/CTS missing: the SE6 FIFO overruns at 3.2 Mbit/s */
    }
    return t->c_ispeed == baud && t->c_ospeed == baud;
}

/* ---------------------------------------------------------------------------------------------
 * 8. The single client slot.
 *
 * `bluetoothd` is the only client C-1 expects, and the reference is built around that: one nexus,
 * one `spec`, and EBUSY while it is being built (`:456-470`). A second connect is refused instead
 * of sharing the FIFO -- two readers of one HCI stream would each see half the events.
 *
 * The `setopt` sequence is modelled exactly as `bt_sk_setopt` runs it, because the order is what
 * `bluetoothd` retries on:
 *
 *   connect  -> owned by `unit`, no nexus, no nexus handle, default spec
 *   setSpec  -> NOT_CONNECTED (ENXIO) / INVALID (EINVAL) / BUSY (EBUSY) / ALREADY (a nexus already
 *               exists: the reference answers 0, `:453`) / OK (spec stored, `creating` set)
 *   nexusBuilt(ok) -> `creating` cleared, `nexus` = ok
 *   nexusAttached(handle) -> `nexusHandle` = the `kern_nexus_t` xpi_connected() was given
 *   closeScope(handle) -> TRUE only when `handle` is *this* session's nexus: that is the call that
 *               sets `closing`, so an old channel's teardown cannot stop the next connection
 *   beginClose -> `closing` set, further setopt answers NOT_CONNECTED
 *   disconnect -> the whole slot is cleared (including `nexusHandle`) and the default spec restored
 *
 * `closing` and `nexusHandle` are what v83's "toggle will not turn off" report is about. The Skywalk
 * teardown (`xpi_pre_disconnect`) can arrive for a nexus that has already been replaced -- the
 * control socket closes, the daemon reconnects, and the *old* nexus's pre_disconnect lands after
 * the new session is live. Setting `closing` unconditionally there makes every later
 * `sync_tx`/`sync_rx` answer ENOTCONN for a session nobody tore down, which is the daemon watching
 * a control it can no longer move. Ownership is therefore recorded per session and compared: the
 * sheng port states exactly this (`porting.toml:663`, "Closing state belongs to the nexus that owns
 * the session, so a channel torn down after its control socket closed cannot block the next
 * connection") and `J716fBtTransport.c:177-187` compares `bt_sk.nexus == nexus` before setting it.
 *
 * `nexusHandle` is an opaque `UINTN` rather than a `kern_nexus_t` on purpose: this header is also
 * compiled by the host suite, which has no Skywalk headers; DaguBtSkywalk.cpp stores the pointer
 * value with a cast and compares it by identity, which is all the ownership rule needs. */
struct DaguBtSkClient {
    BOOL   occupied; /* a `kern_ctl` unit is connected */
    BOOL   closing;  /* DISCONNECT has started: `bt_sk_io_status()` already says ENOTCONN */
    BOOL   creating; /* a nexus build is in flight: the reference's EBUSY window */
    BOOL   nexus;    /* provider + pbufpool + bound instance exist */
    /* The `kern_nexus_t` xpi_connected() handed this session, or 0 before it and after
     * xpi_disconnected(). Compared at xpi_pre_disconnect so only the owner can close the session. */
    UINTN  nexusHandle;
    UINT32 unit;     /* the `kern_ctl` unit that owns the slot */
    INT32  pid;      /* the process that connected, for the status line */
    UINT32 spec[3];  /* the spec the nexus was built from (or the default) */
};

enum DaguBtSkSpecResult : UINT32 {
    DAGU_BT_SK_SPEC_OK = 0,             /* authorised: caller must now build the nexus */
    DAGU_BT_SK_SPEC_ALREADY = 1,        /* a nexus exists; the reference returns 0 here */
    DAGU_BT_SK_SPEC_NOT_CONNECTED = 2,  /* ENXIO */
    DAGU_BT_SK_SPEC_BUSY = 3,           /* EBUSY: another build is in flight */
    DAGU_BT_SK_SPEC_INVALID = 4,        /* EINVAL: len != 12 or a bad spec */
    DAGU_BT_SK_SPEC_RESULT_COUNT = 5,
};

static inline VOID daguBtSkClientReset(DaguBtSkClient *c)
{
    if (c == nullptr) {
        return;
    }
    c->occupied = false;
    c->closing = false;
    c->creating = false;
    c->nexus = false;
    c->nexusHandle = 0u;
    c->unit = 0u;
    c->pid = 0;
    daguBtSkSpecDefault(c->spec);
}

/* Connect `unit`. FALSE when the slot is taken: the second client is refused, never shared. */
static inline BOOL daguBtSkClientConnect(DaguBtSkClient *c, UINT32 unit, INT32 pid)
{
    if (c == nullptr || c->occupied) {
        return false;
    }
    daguBtSkClientReset(c);
    c->occupied = true;
    c->unit = unit;
    c->pid = pid;
    return true;
}

static inline BOOL daguBtSkClientOwnedBy(const DaguBtSkClient *c, UINT32 unit)
{
    return c != nullptr && c->occupied && c->unit == unit;
}

/* IOAOSSKYSETCHANNELSPEC. `len` is passed through so the 12-byte check is part of the same answer
 * (`:445`); `spec` is only read when the length is right.
 */
static inline UINT32 daguBtSkClientSetSpec(DaguBtSkClient *c, UINT32 unit, const UINT32 *spec, UINTN len)
{
    if (c == nullptr || !c->occupied || c->unit != unit || c->closing) {
        return DAGU_BT_SK_SPEC_NOT_CONNECTED;
    }
    if (len != DAGU_BT_SK_SPEC_BYTES || spec == nullptr) {
        return DAGU_BT_SK_SPEC_INVALID;
    }
    if (c->nexus) {
        return DAGU_BT_SK_SPEC_ALREADY;
    }
    if (c->creating) {
        return DAGU_BT_SK_SPEC_BUSY;
    }
    if (!daguBtSkSpecValid(spec)) {
        return DAGU_BT_SK_SPEC_INVALID;
    }
    c->spec[0] = spec[0];
    c->spec[1] = spec[1];
    c->spec[2] = spec[2];
    c->creating = true;
    return DAGU_BT_SK_SPEC_OK;
}

/* The result of the nexus build the caller ran after SPEC_OK. FALSE when the slot changed hands
 * meanwhile (a disconnect raced the build), in which case the caller must tear the nexus down.
 */
static inline BOOL daguBtSkClientNexusBuilt(DaguBtSkClient *c, UINT32 unit, BOOL ok)
{
    if (c == nullptr || !c->occupied || c->unit != unit) {
        return false;
    }
    c->creating = false;
    c->nexus = ok;
    if (!ok) {
        c->nexusHandle = 0u;
        daguBtSkSpecDefault(c->spec);
    }
    return true;
}

/* xpi_connected()'s half: remember *which* nexus owns this session. Called with the transport lock
 * held, under the same `valid` test that lets the connect succeed, so a pre_disconnect that runs
 * before it will not match and cannot close the session it is not about. */
static inline BOOL daguBtSkClientNexusAttached(DaguBtSkClient *c, UINTN handle)
{
    if (c == nullptr || !c->occupied || c->closing || handle == 0u) {
        return false;
    }
    c->nexusHandle = handle;
    return true;
}

/* xpi_disconnected()'s half: the session's nexus is gone, so no later pre_disconnect may claim
 * this slot. FALSE when the handle belongs to somebody else's session (an old teardown arriving
 * after a reconnect) -- the caller then leaves both `closing` and the handle alone. */
static inline BOOL daguBtSkClientNexusDetached(DaguBtSkClient *c, UINTN handle)
{
    if (c == nullptr || handle == 0u || c->nexusHandle != handle) {
        return false;
    }
    c->nexusHandle = 0u;
    return true;
}

/* "Is this pre_disconnect mine?" -- the whole v83 close fix in one predicate. TRUE only when the
 * callback's nexus is the one this session recorded in xpi_connected(); an unrecorded handle (0)
 * matches nothing, so a channel torn down after its control socket closed cannot set `closing` for
 * the connection that replaced it and freeze its sync callbacks at ENOTCONN. */
static inline BOOL daguBtSkClientOwnsNexus(const DaguBtSkClient *c, UINTN handle)
{
    return c != nullptr && c->occupied && handle != 0u && c->nexusHandle == handle;
}

/* DISCONNECT's first half: from here on the slot answers ENOTCONN, but the nexus is still alive
 * so the drain can complete before the rings go away (the reference's `busy` handshake, `:98-110`).
 */
static inline BOOL daguBtSkClientBeginClose(DaguBtSkClient *c, UINT32 unit)
{
    if (c == nullptr || !c->occupied || c->unit != unit) {
        return false;
    }
    c->closing = true;
    return true;
}

/* DISCONNECT's second half: everything is gone, and the next connect starts from the default. */
static inline BOOL daguBtSkClientDisconnect(DaguBtSkClient *c, UINT32 unit)
{
    if (c == nullptr || !c->occupied || c->unit != unit) {
        return false;
    }
    daguBtSkClientReset(c);
    return true;
}

/* ---------------------------------------------------------------------------------------------
 * 9. Counters.
 *
 * The seven numbers C-1's acceptance reads (§3 C-1, items 2-3): a boot where `tx_pkts` and
 * `rx_pkts` move and `drops` stays 0 is a working transport; `power_ops` above 1 says something
 * re-powered the controller and the byte counts after that are not comparable.
 *
 * Every helper tolerates a null block, like `daguBtIrqSampleRecord()`: a counter that faults in
 * an ISR path would be worse than a lost sample.
 * ------------------------------------------------------------------------------------------- */
struct DaguBtSkStats {
    UINT64 ctl_connects; /* accepted `com.apple.uart.sk.bluetooth` connects */
    UINT64 tx_pkts;      /* HCI frames handed to the controller (FIFO -> backend) */
    UINT64 rx_pkts;      /* HCI frames delivered to the client (backend/FIFO -> ring) */
    UINT64 tx_bytes;     /* includes resends: 3.2 Mbit/s makes byte counts the useful rate metric */
    UINT64 rx_bytes;
    UINT64 drops;        /* bytes refused because there was no client or no room */
    UINT64 power_ops;    /* completed power transitions, successful or not */
};

static inline VOID daguBtSkStatsReset(DaguBtSkStats *s)
{
    if (s == nullptr) {
        return;
    }
    s->ctl_connects = 0u;
    s->tx_pkts = 0u;
    s->rx_pkts = 0u;
    s->tx_bytes = 0u;
    s->rx_bytes = 0u;
    s->drops = 0u;
    s->power_ops = 0u;
}

static inline VOID daguBtSkStatsCtlConnect(DaguBtSkStats *s)
{
    if (s != nullptr) {
        s->ctl_connects++;
    }
}

static inline VOID daguBtSkStatsPowerOp(DaguBtSkStats *s)
{
    if (s != nullptr) {
        s->power_ops++;
    }
}

/* One frame of `bytes` went out. A zero-length frame is not a packet: counting it would make the
 * frame counts unusable as the C-1 equality `tx_frames == rx_frames + known-no-answer`.
 */
static inline VOID daguBtSkStatsTx(DaguBtSkStats *s, UINT32 bytes)
{
    if (s == nullptr || bytes == 0u) {
        return;
    }
    s->tx_pkts++;
    s->tx_bytes += bytes;
}

static inline VOID daguBtSkStatsRx(DaguBtSkStats *s, UINT32 bytes)
{
    if (s == nullptr || bytes == 0u) {
        return;
    }
    s->rx_pkts++;
    s->rx_bytes += bytes;
}

/* Bytes the transport had to throw away. Counted in bytes, because a dropped *frame* count would
 * need the reassembler here, and the reassembler is `DaguBtTransportCore.h`'s job.
 */
static inline VOID daguBtSkStatsDrop(DaguBtSkStats *s, UINT32 bytes)
{
    if (s == nullptr || bytes == 0u) {
        return;
    }
    s->drops += bytes;
}

/* ---------------------------------------------------------------------------------------------
 * 9.1 The controller's address, derived instead of configured.
 *
 * The address every consumer on this platform reads (`/chosen`'s `mac-address-bluetooth0`, the DT
 * node, the IOService) has to come from somewhere, and the only thing a board guarantees is its
 * own chip id -- the same `/chosen` `unique-chip-id` DaguKeyStoreProbe.cpp keys its wrapping with.
 * So it is derived: FNV-1a 64 over the domain string first, then the seed, low six bytes, forced
 * to a locally-administered unicast address.
 *
 * Two properties matter and both are pinned by tests: the same chip yields the same address on
 * every boot (a random one would move the controller in the user's paired-device list), and the
 * multicast bit is always clear / the locally-administered bit always set, so the address can
 * never collide with a real vendor BD_ADDR. `outMac[0]` is at least 0x02 after the mask, so an
 * all-zero address is impossible even with no seed at all.
 *
 * `seed == nullptr` / `seedLen == 0` is legal and means "domain only": a platform whose chip id
 * is missing still publishes a usable, stable address instead of 00:00:00:00:00:00.
 * ------------------------------------------------------------------------------------------- */
static inline VOID daguBtDeriveLocalMac(const UINT8 *seed, UINT32 seedLen, UINT8 outMac[6])
{
    if (outMac == nullptr) {
        return;
    }

    UINT64 hash = 0xcbf29ce484222325ULL; /* FNV-1a 64 offset basis */
    const CHAR8 domain[] = "unixnu-dagu-bluetooth";
    for (UINT32 i = 0u; i < (UINT32)(sizeof(domain) - 1u); i++) {
        hash = (hash ^ (UINT8)domain[i]) * 0x100000001b3ULL;
    }
    if (seed != nullptr) {
        for (UINT32 i = 0u; i < seedLen; i++) {
            hash = (hash ^ seed[i]) * 0x100000001b3ULL;
        }
    }

    for (UINT32 i = 0u; i < (UINT32)DAGU_BT_SK_MAC_BYTES; i++) {
        outMac[i] = (UINT8)(hash >> (i * 8u));
    }
    /* Locally administered (bit 1), unicast (bit 0 clear). Masked rather than assigned: whatever
     * the hash put in the other six bits is kept, so the address still differs per chip. */
    outMac[0] = (UINT8)((outMac[0] & 0xFEu) | 0x02u);
}

/* Implemented by DaguBtProbe.cpp, beside the rest of the board glue. Fills `outMac` with the
 * published address when it is non-null. TRUE once the identity is out; a call in which nothing
 * could be published answers FALSE and is retried by the next one, but the derived address itself
 * never changes. Idempotent, never blocks, never panics, and safe before the DT is readable.
 */
BOOL dagu_bt_publish_identity(UINT8 outMac[6]);

/* ---------------------------------------------------------------------------------------------
 * 10. The `bt.sk` status block and its line.
 *
 * The snapshot is a plain value: the kernel half fills it under its lock and the console formats
 * it afterwards, so no reader ever holds a lock while a UART drain waits for one.
 * ------------------------------------------------------------------------------------------- */
struct DaguBtSkSnapshot {
    UINT32 state;
    UINT32 baud;
    INT32  boot; /* DAGU_BT_SK_BOOT_PENDING / READY / an errno */
    CHAR8  firmware[DAGU_BT_SK_FIRMWARE_MAX];
    BOOL   connected;
    BOOL   closing;
    BOOL   nexus;
    /* The Phase C-2 identity (§9.1). `identityPublished` is what `dagu_bt_publish_identity()`
     * answered, and `localMac` is the address it published: the console line reports both, because
     * "the transport is RUNNING but the UI shows no Bluetooth" is exactly the state a reader has to
     * be able to tell apart from "identity out, stack still connecting". Both are zero before any
     * publish, which prints as `pub=0 mac=00:00:00:00:00:00` -- never as a plausible address. The
     * two IRQ counters below are the same kind of out-of-band fact: `daguBtSkSnapshotRead()` zeroes
     * them and `dagu_bt_sk_snapshot()` fills them from DaguBtIrqTransport, so a stack caller that
     * only knows the transport state still gets a coherent line (`irq_drops=0 masked=0`). */
    BOOL   identityPublished;
    UINT8  localMac[DAGU_BT_SK_MAC_BYTES];
    UINT32 irqDrops;  /* DaguBtIrqSnapshot.rx_drops: the ISR refused it or the ring overflowed */
    UINT32 irqMasked; /* DaguBtIrqSnapshot.masked: 1 = the storm guard masked SE6's line */
    INT32  pid;
    UINT32 unit;
    UINT32 spec[3];
    DaguBtSkStats stats;
};

static inline VOID daguBtSkSnapshotRead(DaguBtSkSnapshot *out, UINT32 state, UINT32 baud, INT32 boot,
                                        const CHAR8 *firmware, const DaguBtSkClient *client,
                                        const DaguBtSkStats *stats)
{
    if (out == nullptr) {
        return;
    }
    for (UINT32 i = 0u; i < sizeof(*out); i++) {
        ((UINT8 *)out)[i] = 0u;
    }
    out->state = state;
    out->baud = baud;
    out->boot = boot;
    daguBtSkSpecDefault(out->spec);

    if (firmware != nullptr) {
        UINT32 i = 0u;
        for (; i + 1u < DAGU_BT_SK_FIRMWARE_MAX && firmware[i] != '\0'; i++) {
            out->firmware[i] = firmware[i];
        }
        out->firmware[i] = '\0'; /* bounded copy: the label is read from firmware, never trusted */
    }
    if (client != nullptr) {
        out->connected = client->occupied;
        out->closing = client->closing;
        out->nexus = client->nexus;
        out->pid = client->pid;
        out->unit = client->unit;
        for (UINT32 i = 0u; i < 3u; i++) {
            out->spec[i] = client->spec[i];
        }
    }
    if (stats != nullptr) {
        out->stats = *stats;
    }
}

/* `ok=1` in the status line: the one predicate §3 C-1's first acceptance item asks for. A client
 * being absent is not a failure -- with `dagu-bt-sk=1` and no `bluetoothd` yet, the provider must
 * still be up and `connected=0` is the expected reading (acceptance item 4).
 */
static inline BOOL daguBtSkReady(const DaguBtSkSnapshot &snapshot)
{
    return snapshot.state == DAGU_BT_SK_STATE_RUNNING && snapshot.boot == DAGU_BT_SK_BOOT_READY &&
           daguBtSkSpecValid(snapshot.spec);
}

/* Minimal bounded text sink: the kernel half may format into a stack line and the host test may
 * compare the result. `capacity` includes the terminating NUL, and every helper returns FALSE the
 * moment the next byte does not fit, so a long railed field can never split a line.
 */
struct DaguBtSkText {
    CHAR8 *out;
    UINTN  capacity;
    UINTN  used;
};

static inline VOID daguBtSkTextInit(DaguBtSkText *sink, CHAR8 *out, UINTN capacity)
{
    if (sink == nullptr) {
        return;
    }
    sink->out = out;
    sink->capacity = capacity;
    sink->used = 0u;
    if (out != nullptr && capacity > 0u) {
        out[0] = '\0';
    }
}

static inline BOOL daguBtSkTextPut(DaguBtSkText *sink, CHAR8 c)
{
    if (sink == nullptr || sink->out == nullptr || sink->capacity == 0u) {
        return false;
    }
    if (sink->used + 1u >= sink->capacity) {
        return false; /* one byte must stay reserved for the NUL */
    }
    sink->out[sink->used++] = c;
    sink->out[sink->used] = '\0';
    return true;
}

static inline BOOL daguBtSkTextStr(DaguBtSkText *sink, const CHAR8 *str)
{
    if (sink == nullptr || str == nullptr) {
        return false;
    }
    for (UINTN i = 0u; str[i] != '\0'; i++) {
        if (!daguBtSkTextPut(sink, str[i])) {
            return false;
        }
    }
    return true;
}

static inline BOOL daguBtSkTextDec(DaguBtSkText *sink, UINT64 value)
{
    CHAR8 digits[20];
    UINT32 count = 0u;
    do {
        digits[count++] = (CHAR8)('0' + (CHAR8)(value % 10u));
        value /= 10u;
    } while (value != 0u && count < (UINT32)sizeof(digits));
    while (count > 0u) {
        if (!daguBtSkTextPut(sink, digits[--count])) {
            return false;
        }
    }
    return true;
}

/* Signed decimal, because `boot` is -1 while the bring-up is pending and printing it as
 * 4294967295 on a console is how "pending" gets read as "failed". The magnitude is widened
 * *before* it is negated: `-value` on INT32_MIN is the one input that overflows in place.
 */
static inline BOOL daguBtSkTextSigned(DaguBtSkText *sink, INT32 value)
{
    if (sink == nullptr) {
        return false;
    }
    if (value < 0) {
        const UINT64 magnitude = (UINT64)(0 - (INT64)value);
        return daguBtSkTextPut(sink, '-') && daguBtSkTextDec(sink, magnitude);
    }
    return daguBtSkTextDec(sink, (UINT64)value);
}

/* Two lower-case hex digits, for the address the line reports. Spelled out instead of `%02x`
 * because this formatter never touches a printf: a MAC is the only hex on the line, so two
 * nibbles are cheaper than a format engine.
 */
static inline BOOL daguBtSkTextHex2(DaguBtSkText *sink, UINT8 value)
{
    const UINT8 hi = (UINT8)((value >> 4) & 0x0Fu);
    const UINT8 lo = (UINT8)(value & 0x0Fu);
    return daguBtSkTextPut(sink, (CHAR8)(hi < 10u ? ('0' + hi) : ('a' + (hi - 10u)))) &&
           daguBtSkTextPut(sink, (CHAR8)(lo < 10u ? ('0' + lo) : ('a' + (lo - 10u))));
}

/* The `bt.sk` line. One line, fixed field order, so a diff between two boots is readable and the
 * host test can pin the whole string instead of hunting substrings:
 *
 *   [bt sk] state=running ok=1 baud=3200000 boot=0 ctl=com.apple.uart.sk.bluetooth
 *   client=pid:123/unit=0 nexus=1 closing=0 buf=2048 slots=16/16
 *   ctl_connects=1 power_ops=1 tx=3/120 rx=5/200 drops=0 fw=...
 *   pub=1 mac=02:1a:9d:90:73:9e irq_drops=0 masked=0
 *
 * `pub=`/`mac=` keep the reason they were put at the tail: v78's reading was
 * `state=running ctl_connects=0` with no Bluetooth in the settings UI, and the one field that
 * tells those two apart is whether the identity was ever published -- so it stays in the tail of
 * the line, where a reader lands without scanning.
 *
 * `irq_drops=`/`masked=` follow it, and they are the *ISR ring's* numbers, not the transport's
 * (DaguBtIrqTransport.cpp `gStats.rx_drops` / `gStats.masked`): with `drops=0` on this line and
 * `irq_drops` climbing, the loss happened between the controller and the handler; with `masked=1`
 * the storm guard took the line, so no frame can arrive and the difference between "Bluetooth is
 * broken" and "the interrupt is" is already on the line. They are last because they are read
 * last, after the transport's own account has been believed.
 *
 * Returns the bytes written (0 when nothing fit, in which case `out` is an empty string).
 * ------------------------------------------------------------------------------------------- */
static inline UINTN daguBtSkFormat(CHAR8 *out, UINTN capacity, const DaguBtSkSnapshot &snapshot)
{
    if (out == nullptr || capacity < 2u) {
        if (out != nullptr && capacity > 0u) {
            out[0] = '\0';
        }
        return 0u;
    }
    out[0] = '\0';

    DaguBtSkText sink;
    daguBtSkTextInit(&sink, out, capacity);

    BOOL ok = daguBtSkTextStr(&sink, "[bt sk] state=") &&
              daguBtSkTextStr(&sink, daguBtSkStateName(snapshot.state)) &&
              daguBtSkTextStr(&sink, " ok=") &&
              daguBtSkTextDec(&sink, daguBtSkReady(snapshot) ? 1u : 0u) &&
              daguBtSkTextStr(&sink, " baud=") && daguBtSkTextDec(&sink, snapshot.baud) &&
              daguBtSkTextStr(&sink, " boot=") && daguBtSkTextSigned(&sink, snapshot.boot) &&
              daguBtSkTextStr(&sink, " ctl=") && daguBtSkTextStr(&sink, DAGU_BT_SK_CTL_NAME) &&
              daguBtSkTextStr(&sink, " client=");
    if (ok) {
        if (snapshot.connected) {
            ok = daguBtSkTextStr(&sink, "pid:") && daguBtSkTextSigned(&sink, snapshot.pid) &&
                 daguBtSkTextStr(&sink, "/unit=") && daguBtSkTextDec(&sink, snapshot.unit);
        } else {
            ok = daguBtSkTextStr(&sink, "none");
        }
    }
    if (!ok) {
        out[0] = '\0';
        return 0u;
    }

    ok = daguBtSkTextStr(&sink, " nexus=") && daguBtSkTextDec(&sink, snapshot.nexus ? 1u : 0u) &&
         daguBtSkTextStr(&sink, " closing=") && daguBtSkTextDec(&sink, snapshot.closing ? 1u : 0u) &&
         daguBtSkTextStr(&sink, " buf=") && daguBtSkTextDec(&sink, snapshot.spec[0]) &&
         daguBtSkTextStr(&sink, " slots=") && daguBtSkTextDec(&sink, snapshot.spec[1]) &&
         daguBtSkTextStr(&sink, "/") && daguBtSkTextDec(&sink, snapshot.spec[2]) &&
         daguBtSkTextStr(&sink, " ctl_connects=") && daguBtSkTextDec(&sink, snapshot.stats.ctl_connects) &&
         daguBtSkTextStr(&sink, " power_ops=") && daguBtSkTextDec(&sink, snapshot.stats.power_ops) &&
         daguBtSkTextStr(&sink, " tx=") && daguBtSkTextDec(&sink, snapshot.stats.tx_pkts) &&
         daguBtSkTextStr(&sink, "/") && daguBtSkTextDec(&sink, snapshot.stats.tx_bytes) &&
         daguBtSkTextStr(&sink, " rx=") && daguBtSkTextDec(&sink, snapshot.stats.rx_pkts) &&
         daguBtSkTextStr(&sink, "/") && daguBtSkTextDec(&sink, snapshot.stats.rx_bytes) &&
         daguBtSkTextStr(&sink, " drops=") && daguBtSkTextDec(&sink, snapshot.stats.drops) &&
         daguBtSkTextStr(&sink, " fw=") && daguBtSkTextStr(&sink, snapshot.firmware) &&
         daguBtSkTextStr(&sink, " pub=") &&
         daguBtSkTextDec(&sink, snapshot.identityPublished ? 1u : 0u) &&
         daguBtSkTextStr(&sink, " mac=") &&
         daguBtSkTextHex2(&sink, snapshot.localMac[0]) && daguBtSkTextPut(&sink, ':') &&
         daguBtSkTextHex2(&sink, snapshot.localMac[1]) && daguBtSkTextPut(&sink, ':') &&
         daguBtSkTextHex2(&sink, snapshot.localMac[2]) && daguBtSkTextPut(&sink, ':') &&
         daguBtSkTextHex2(&sink, snapshot.localMac[3]) && daguBtSkTextPut(&sink, ':') &&
         daguBtSkTextHex2(&sink, snapshot.localMac[4]) && daguBtSkTextPut(&sink, ':') &&
         daguBtSkTextHex2(&sink, snapshot.localMac[5]) &&
         daguBtSkTextStr(&sink, " irq_drops=") && daguBtSkTextDec(&sink, snapshot.irqDrops) &&
         daguBtSkTextStr(&sink, " masked=") && daguBtSkTextDec(&sink, snapshot.irqMasked);
    if (!ok) {
        out[0] = '\0';
        return 0u;
    }
    return sink.used;
}

/* ---------------------------------------------------------------------------------------------
 * 11. The kernel half (`DaguBtSkywalk.cpp`), declared only.
 *
 * The four entry points are the whole surface: `init` registers the nexus provider, the `kern_ctl`
 * and the three sysctls and is idempotent; `start`/`stop` drive the power machine; `snapshot`
 * copies the block the console formats. `init` returning FALSE means the boot must continue
 * without Bluetooth -- Phase A/B's `bt.*` verbs stay usable, which is C-1's rollback.
 *
 * They are spelled with `types.h` types only, so this header stays includable from the host test
 * (which never links them: `run-host-tests.sh` type-checks the kernel half with -fsyntax-only).
 * ------------------------------------------------------------------------------------------- */
BOOL dagu_bt_sk_init(VOID);
VOID dagu_bt_sk_start(VOID);
VOID dagu_bt_sk_stop(VOID);
VOID dagu_bt_sk_snapshot(DaguBtSkSnapshot *out);

/* ---------------------------------------------------------------------------------------------
 * 12. `bt.sk [status|start|stop]` and the hardware half's contract.
 *
 * The console verb exists for the same reason `bt.phaseb` and `bt.irqtest` do: with
 * `dagu-bt-sk=0` -- the board default, and the documented C-1 rollback -- nothing on the boot path
 * touches the transport, so the only way to bring it up is a console command. Exactly three
 * arguments are legal and anything else means `status` (a bare `bt.sk` must never start a power
 * sequence by accident, so the default is the read-only verb).
 *
 * The two backend calls are the seam between this file's kernel half (`DaguBtSkywalk.cpp`, which
 * owns the kern_ctl/nexus/sysctl machinery) and the hardware half (`DaguBtProbe.cpp`, which owns
 * SE6, the rails and the proven Phase B sequence). They are declared here so both halves agree on
 * one signature and the host test sees the same spelling.
 *
 *   dagu_bt_sk_backend_power(TRUE)   probe + firmware download + 3.2 Mbit/s + hand-off + attach
 *   dagu_bt_sk_backend_power(FALSE)  detach the line and stop the RX sequencer
 *
 * The hand-off is Phase C-1's last polled-path step and it is not optional, because it is what
 * makes the controller the device userland just published: one `HCI_Reset` whose
 * `04 0e 04 01 03 0c 00` answer is checked (the handler inherits a clean parser from it), a 25 ms
 * settle, then QCA `0xFC14` writing the derived BD_ADDR so `Read_BD_ADDR` (0x1009) matches the DT
 * and IORegistry address. The passive LE scan Phase B runs on its console path is deliberately
 * skipped on this one: three seconds of advertising reports in front of `bluetoothd`'s first
 * command is stale framing, not a proof of anything the stack needs.
 *
 * `firmware` is filled with the label `kern.qbt_firmware` reports; `error` receives 0 or the
 * errno that stopped the sequence, which becomes `kern.qbt_boot`'s non-zero value.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtSkArg : UINT32 {
    DAGU_BT_SK_ARG_STATUS = 0, /* `bt.sk` / `bt.sk status` -- print the block, change nothing */
    DAGU_BT_SK_ARG_START = 1,  /* `bt.sk start`  -- power the controller and register the ctl */
    DAGU_BT_SK_ARG_STOP = 2,   /* `bt.sk stop`   -- detach the line and go back to idle */
    DAGU_BT_SK_ARG_COUNT = 3,
};

/* Self-contained exact word match: this header includes "types.h" and nothing else, so it cannot
 * borrow DaguBtCore.h's daguBtTokenIs(). "star" is not "start" and "stops" is not "stop". */
static inline BOOL daguBtSkTokenIs(const CHAR8 *token, UINTN length, const CHAR8 *word)
{
    UINTN i = 0u;

    for (; i < length && word[i] != '\0'; i++) {
        if (token[i] != word[i]) {
            return false;
        }
    }
    return (i == length) && (word[i] == '\0');
}

static inline UINT32 daguBtSkArg(const CHAR8 *rest)
{
    if (rest == nullptr) {
        return DAGU_BT_SK_ARG_STATUS;
    }
    UINTN at = 0u;
    while (rest[at] == ' ' || rest[at] == '\t') {
        at++;
    }
    const CHAR8 *token = rest + at;
    UINTN length = 0u;
    while (token[length] != '\0' && token[length] != ' ' && token[length] != '\t' &&
           token[length] != '\r' && token[length] != '\n') {
        length++;
    }
    /* Exact words, the same discipline as daguBtProbeArg(): "star" is not "start". */
    if (daguBtSkTokenIs(token, length, "start")) {
        return DAGU_BT_SK_ARG_START;
    }
    if (daguBtSkTokenIs(token, length, "stop")) {
        return DAGU_BT_SK_ARG_STOP;
    }
    return DAGU_BT_SK_ARG_STATUS;
}

static inline const CHAR8 *daguBtSkArgName(UINT32 arg)
{
    switch (arg) {
    case DAGU_BT_SK_ARG_START: return "start";
    case DAGU_BT_SK_ARG_STOP:  return "stop";
    case DAGU_BT_SK_ARG_STATUS:
    default:                   return "status";
    }
}

/* Implemented by DaguBtProbe.cpp. `enable` FALSE is the stop half; both are idempotent. */
BOOL dagu_bt_sk_backend_power(BOOL enable, CHAR8 *firmware, UINTN capacity, INT32 *error);
VOID dagu_bt_sk_backend_stop(VOID);

#endif /* DAGU_BT_SK_CORE_H */
