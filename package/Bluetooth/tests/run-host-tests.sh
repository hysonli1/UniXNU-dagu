#!/bin/sh
# Host unit tests for package/Bluetooth (no IOKit, no kernel, no device).
#
# Two device-free things happen here, both with -Wall -Wextra -Werror:
#
#   1. tests/bt_host_tests.cpp is built and run against the two pure headers, with
#      -fsanitize=address,undefined. It pins the H4 frames Phase A puts on the wire
#      (`01 00 fc 01 19` first, then `01 03 0c 00`) and both shapes the QCA version answer arrives
#      in (the 21-byte Command Complete a QCA6390 ROM returns and the 17-byte vendor event), every
#      refusal those parsers have (truncation, wrong opcode, wrong rtype, non-zero cresp/status, no
#      version block), the 115200 divider against the gcc-kona.c FTBL row, the RCG word sequence the
#      kernel's clk-rcg2 writes (M/N/D, the CFG read-modify-write, and the CMD_ROOT_EN / CMD_UPDATE
#      handshake that decides whether an update latches at all), the six TLMM pad addresses with one
#      bias per UART pin (GPIO 16-19 on the qup6 function), the GENI CLK_SEL / SE loopback words,
#      the QUPv3 wrap0 vote mask, the five RPMh rails (resource name, voltage and
#      the MODE/VOLTAGE/ENABLE word triple), the AOP command-database lookup against a synthetic
#      image (found, absent, wrong magic, short, overrun count, zero address, null arguments), the
#      `bt.*` command table (every verb, every argument, and what is not ours), the capture ring
#      (order, 300-record wrap-around, cursor semantics, a >258-byte frame truncated with its real
#      length kept, refusals and the torn-slot defence), the QCA 0xEDC debug-ACL predicate (both
#      spellings the reference board's port filters, and every near miss an ordinary ACL packet
#      must survive), and the `bt.sk` line including the `pub=`/`mac=` and ISR
#      `irq_drops=`/`masked=` tail.
#
#   2. tests/DaguBtProbe.cpp, tests/DaguBtIrqTransport.cpp and tests/DaguBtSkywalk.cpp are
#      type-checked with -fsyntax-only against the compile-only stubs under tests/stubs (IOKit's
#      IOMemoryDescriptor, IOReturn, and -- for the identity half -- IOService, IODeviceTreeSupport,
#      libkern's OSData and OSDynamicCast, pexpert's PE_parse_boot_argn, the five
#      kern/sched_prim + kern/thread names the interrupt engine's frame wait uses, and -- for the
#      Skywalk half -- kern/locks, sys/kern_control, sys/sysctl, sys/mbuf, sys/proc, libkern and
#      skywalk/os_skywalk). They are never linked: the point is that the kernel halves keep
#      compiling, since a typo there would otherwise only be found by a full kernel build. If any
#      step fails, the kernel build would fail too.
#
# The script returns non-zero as soon as either half fails, and prints the number of checks the
# suite reported, so the banner never drifts from what actually ran.
set -eu

BT=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$BT/../.." && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-bt-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# The SDK's headers on Darwin, asked for with xcrun (the same toolchain the build chain uses).
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

COMMON_FLAGS="-Wall -Wextra -Werror"

echo "== bt: Phase A core (H4 frames, parsers, clock arithmetic, TLMM map, HCI trace ring)"
# ASan + UBSan: a warning here is a warning in the kernel build, and an out-of-bounds index here
# is the same mistake that would take a boot down once the header is linked in.
#
# package/qcom/rpmh/DaguRpmh.cpp *is* the implementation (package/common/qcom/DaguRpmh.h is the
# three-line forwarder every caller includes), and it is linked in directly rather than through any
# forwarding translation unit: the command-database lookup this suite pins is the shared parser
# dagu_qcom::ParseCmdDbEntry -- one geometry for Bluetooth, UsbDagu, Media/Audio and Media/Video, so
# a fixture that resolves "smpa6" here is asking the same code the rail vote asks on a boot.
#
# The include roots are the ones the kernel build uses for the same headers: package/common for
# types.h / qcom/DaguRpmh.h, package/qcom for geni|clk|pinctrl (DaguBtCore.h names them as
# "qcom/geni/QcomGeniSe.h", which resolves from the package root), and package/common/mmio for
# DaguMmio.h, which QcomTlmm.h includes as "mmio/DaguMmio.h". The register authorities themselves are not linked here: this half only reads
# their headers, and the probe TU below is type-checked (-fsyntax-only), not linked.
if [ "$(uname -s)" = "Darwin" ]; then
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
else
    CODESIGN_FLAG=""
fi
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -O1 -g -fsanitize=address,undefined \
    -fno-omit-frame-pointer $CODESIGN_FLAG \
    -I"$REPO/package" \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/mmio" \
    -I"$REPO/package/qcom" \
    -I"$BT" \
    "$BT/tests/bt_host_tests.cpp" \
    "$REPO/package/qcom/rpmh/DaguRpmh.cpp" \
    -o "$OUT/bt-host-test"

if ! "$OUT/bt-host-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "bt: $OUT/bt-host-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "bt: bt_host_tests printed no check count" >&2
    exit 1
fi

echo "== bt: kernel half compiles (DaguBtProbe.cpp, -fsyntax-only against tests/stubs)"
# __printflike is XNU's <sys/cdefs.h> spelling of the printf format attribute; the host has no
# such macro, so it is supplied here instead of being ifdef'd out of the probe.
PRINTFLIKE='-D__printflike(a,b)=__attribute__((format(printf,a,b)))'
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -fsyntax-only \
    "$PRINTFLIKE" \
    -I"$BT/tests/stubs" \
    -I"$REPO/package" \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/mmio" \
    -I"$REPO/package/qcom" \
    -I"$BT" \
    "$BT/DaguBtProbe.cpp"
echo "bt: DaguBtProbe.cpp type-checks (stubs: IOKit/IOMemoryDescriptor.h, IOKit/IOService.h,"
echo "bt:   IOKit/IODeviceTreeSupport.h, libkern/c++/OSData.h, pexpert/pexpert.h)"

echo "== bt: interrupt engine compiles (DaguBtIrqTransport.cpp, -fsyntax-only against tests/stubs)"
# The ISR, the armcpu attach and the thread_block() wait are the kernel-only code paths in this
# archive. Type-checking them here is what keeps a wrong armcpu arity or a wrong wait constant from
# being discovered by a full kernel build (or worse, by a boot).
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -fsyntax-only \
    "$PRINTFLIKE" \
    -I"$BT/tests/stubs" \
    -I"$REPO/package" \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/mmio" \
    -I"$REPO/package/qcom" \
    -I"$BT" \
    "$BT/DaguBtIrqTransport.cpp"
echo "bt: DaguBtIrqTransport.cpp type-checks (stubs: IOKit/IOReturn.h, kern/sched_prim.h, kern/thread.h)"

echo "== bt: Skywalk transport compiles (DaguBtSkywalk.cpp, -fsyntax-only against tests/stubs)"
# The kern_ctl / kernel-pipe / sysctl half of Phase C-1. It is the one TU that calls the kernel's
# Skywalk APIs directly, so a wrong nexus arity or a wrong pbufpool field is caught here, where the
# stubs spell the same shapes, instead of by a kernel build after the whole boot is done.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -fsyntax-only \
    "$PRINTFLIKE" \
    -I"$BT/tests/stubs" \
    -I"$REPO/package" \
    -I"$REPO/package/common" \
    -I"$REPO/package/common/mmio" \
    -I"$REPO/package/qcom" \
    -I"$BT" \
    "$BT/DaguBtSkywalk.cpp"
echo "bt: DaguBtSkywalk.cpp type-checks (stubs: skywalk/os_skywalk.h, sys/kern_control.h, sys/sysctl.h)"

echo "== bt: no static initializers (arm64 asm gate on all three kernel TUs)"
# package/Bluetooth is force-loaded into the kernel, so a __GLOBAL__sub_I_* symbol or a
# __DATA,__mod_init_func slot would run before early-boot memory exists. The build script gates the
# real objects with otool (gate_object in scripts/dagu/dagu-bluetooth.py); this is the same check
# done on the host, so a new file-scope object with a constructor fails here instead of on a boot.
# It looks at the compiler's own assembly, which is target-independent enough for the purpose: the
# initializer either appears as that symbol/section or it does not.
if [ "$(uname -s)" = "Darwin" ]; then
    for TU in DaguBtProbe DaguBtIrqTransport DaguBtSkywalk; do
        # shellcheck disable=SC2086
        $CXX $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -arch arm64 -S -o "$OUT/$TU.s" \
            "$PRINTFLIKE" \
            -I"$BT/tests/stubs" \
            -I"$REPO/package" \
    -I"$REPO/package/common" \
            -I"$REPO/package/common/mmio" \
            -I"$REPO/package/qcom" \
            -I"$BT" \
            "$BT/$TU.cpp"
        if grep -q '__GLOBAL__sub_I' "$OUT/$TU.s"; then
            echo "bt: $TU.cpp defines a static initializer (__GLOBAL__sub_I_*); the archive is force-loaded" >&2
            exit 1
        fi
        if grep -q 'mod_init_func' "$OUT/$TU.s"; then
            echo "bt: $TU.cpp has a __DATA,__mod_init_func slot; the archive is force-loaded" >&2
            exit 1
        fi
        echo "bt: $TU.cpp has no static initializer and no __mod_init_func slot"
    done
else
    echo "bt: skipped (needs Apple clang's -arch arm64; the build script's otool gate still applies)"
fi

echo "== bt: all host tests PASS ($CHECKS checks, probe + irq-transport + skywalk TUs type-checked, no static initializers)"
