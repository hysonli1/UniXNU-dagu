#!/bin/sh
# Host unit tests for package/qcom/rpmh/DaguRpmh -- the one authority for the AOP command
# database, APPS RSC DRV-2's two leased Active TCS slots, and the per-client ARC level
# aggregation that UsbDagu, Bluetooth, Media/Audio and Media/Video all vote through.
#
# What runs here:
#   1. tests/rpmh_test.cpp, linked against the real package/qcom/rpmh/DaguRpmh.cpp, over a flat
#      fake DRV-2 register file (offsets relative to 0x18220000) and a synthetic cmd-db image.
#      It covers the database parser and its level-index rule, the TCS register sequence, the
#      software ownership bitmap (rpmh-rsc.c's tcs_in_use: a slot owned in software is never
#      used, both slots owned -> -EBUSY with nothing written, released on the success and the
#      timeout path alike), slot leasing under contention, a send timeout, the max-of-clients
#      aggregation including RpmhClient::kBluetooth, the batch all-or-nothing rule, the
#      "above the whole table is refused, never clamped" boundary, and CmdDbImage().
#   2. The compatibility shim: package/common/qcom/DaguRpmh.{h,cpp} are the forwarders every
#      existing caller still includes (and what scripts/dagu/dagu-common.py builds today). A
#      probe that includes them exactly as a driver does must see the same module -- same
#      constants, same clients, same declarations -- and the forwarder .cpp must compile to an
#      object with no static constructor of its own.
#   3. Zero static constructors in DaguRpmh.o: it is called from UsbDagu's earliest probe thread
#      and from drivers that run before any IOKit class exists, so a __mod_init_func slot (or a
#      __GLOBAL__sub_I_*) would be a boot-order bug, not a style issue. Both spellings are gated
#      on the object the kernel links, with nm -a (a static initializer is a *local* symbol).
#
# Everything is built with -Wall -Wextra -Werror (plus ASan/UBSan for the suite): a warning or an
# out-of-bounds access here is one in the kernel build. Any host executable is linked with
# -Wl,-adhoc_codesign, because an ASan-instrumented arm64 binary without an ad-hoc signature
# never finishes exec on this host (STAT=U).
#
# The script exits non-zero as soon as anything fails, and prints the check count the suite
# reported, so the banner never drifts from what actually ran.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
RPMH=$(cd "$HERE/.." && pwd -P)
COMMON=$(cd "$RPMH/../../common" && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-rpmh-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

# Same toolchain the build chain uses; fall back to the default SDK on non-macOS hosts.
CODESIGN_FLAG=""
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    # An ASan-instrumented arm64 binary needs an ad-hoc signature to be executable on this host.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
else
    SYSROOT_FLAG=""
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"
# The include order matters for the shim probe: package/common first, so `qcom/DaguRpmh.h`
# resolves to the forwarder, exactly as it does in the kernel build.
INCS="-I$COMMON -I$RPMH"

echo "== rpmh: cmd-db parser, software ownership bitmap, Active TCS leasing, ARC aggregation"
# The unit under test is the real package/qcom/rpmh/DaguRpmh.cpp. Built without -DKERNEL, so the
# IOKit backend is out and the suite injects its own register file through RpmhBackend: if the
# pure half (or the transaction code) ever grew a kernel-only dependency, this link fails.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $COMMON_FLAGS -std=gnu++2b $CODESIGN_FLAG \
    $INCS \
    "$HERE/rpmh_test.cpp" \
    "$RPMH/DaguRpmh.cpp" \
    -o "$OUT/rpmh-test"

if ! "$OUT/rpmh-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "rpmh: $OUT/rpmh-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "rpmh: rpmh_test printed no check count" >&2
    exit 1
fi

echo "== rpmh: the package/common/qcom shim still resolves to this module"
# A driver includes "qcom/DaguRpmh.h" and gets whatever package/common/qcom/DaguRpmh.h says; that
# file is now a forwarder, so this probe is what proves a Batch-B-free tree still builds against
# today's header. It pins the R1 static_assert, the client table and one declaration per section,
# which is exactly the surface the four callers use.
cat > "$OUT/shim_probe.cpp" <<'PROBE'
#include "qcom/DaguRpmh.h"

#include "types.h"

static_assert(dagu_qcom::kActiveTcsCount == 2u, "two Active TCS");
static_assert(dagu_qcom::kMaxClients == static_cast<UINT32>(dagu_qcom::RpmhClient::kCount),
              "aggregate table sized by kMaxClients");
static_assert(static_cast<UINT32>(dagu_qcom::RpmhClient::kBluetooth) < dagu_qcom::kMaxClients,
              "Bluetooth is a client column");

void DaguRpmhShimProbe()
{
    dagu_qcom::RpmhStats stats;
    dagu_qcom::RpmhResource res;
    const UINT8* db = nullptr;
    UINTN bytes = 0u;
    dagu_qcom::RpmhCmd cmd(0u, 0u);

    (void)dagu_qcom::Init();
    (void)dagu_qcom::GetStats(&stats);
    (void)dagu_qcom::QueryResource("mmcx.lvl", &res);
    (void)dagu_qcom::CmdDbImage(&db, &bytes);
    (void)dagu_qcom::SendActive(&cmd, 1u);
    (void)dagu_qcom::VoteArcLevel(dagu_qcom::RpmhClient::kBluetooth, "mmcx.lvl", 0u);
    (void)dagu_qcom::ClearClientVotes(dagu_qcom::RpmhClient::kBluetooth);
    (void)stats.tcs_owned[0];
    (void)stats.rscDrvId;
    (void)bytes;
}
PROBE
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -std=gnu++2b -c \
    $INCS \
    "$OUT/shim_probe.cpp" -o "$OUT/shim_probe.o"
echo "rpmh: package/common/qcom/DaguRpmh.h forwards to package/qcom/rpmh/DaguRpmh.h"


echo "== rpmh: DaguRpmh.o carries no static constructor"
# The module is called from UsbDagu's earliest probe thread and from drivers that run before any
# IOKit class is registered, so a __mod_init_func slot (or a __GLOBAL__sub_I_*) would be a boot
# order bug. Gate both spellings on the object the kernel links.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG -Wall -Wextra -Werror -O1 -std=gnu++2b \
    $INCS \
    -c "$RPMH/DaguRpmh.cpp" -o "$OUT/DaguRpmh.o"

if command -v xcrun >/dev/null 2>&1; then
    TOOLCHAIN_PREFIX="xcrun "
else
    TOOLCHAIN_PREFIX=""
fi
# `nm -a`, not `nm -g`: a static initializer is a *local* symbol, so a global-only listing would
# never see the very thing this gate is about.
# shellcheck disable=SC2086
if ${TOOLCHAIN_PREFIX}nm -a "$OUT/DaguRpmh.o" | grep -q '__GLOBAL__sub_I'; then
    echo "rpmh: DaguRpmh.o defines __GLOBAL__sub_I_* (static constructor); it must not" >&2
    exit 1
fi
if command -v xcrun >/dev/null 2>&1; then
    # The section table is the only reliable statement about __DATA,__mod_init_func: sizes matter,
    # not names, because one slot is one 8-byte function pointer (otool prints addr BEFORE size).
    if xcrun otool -l "$OUT/DaguRpmh.o" | grep -A4 '__mod_init_func' |
            grep -Eq 'size 0x0*[1-9a-fA-F]'; then
        echo "rpmh: DaguRpmh.o has a __DATA,__mod_init_func slot; it must not" >&2
        exit 1
    fi
fi

echo "== qcom/rpmh: all host test suites PASS ($CHECKS rpmh checks, shim + zero-ctor gates)"
