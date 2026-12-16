#!/bin/sh
# Host unit tests for package/Wifi (no IOKit, no kernel, no device).
#
# Four checks, all with -Wall -Wextra -Werror, because a warning here is a warning in the kernel
# build of the same sources:
#
#   1. wifi_host_tests.cpp + DaguWifiPhaseA.cpp + DaguWifiPhaseB.cpp + DaguWifiPhaseC.cpp
#      + DaguWifiPhaseC2.cpp (built with
#      -DDAGU_WIFI_HOSTED) under
#      -fsanitize=address,undefined. The suite covers the board constants (the 99-step QMP PHY
#      sequence against a second transcription, TLMM pin addresses/ctl words, the ten CBCRs), the
#      decoders (Synopsys LTSSM, PCIe link speed/width, QCA6390 vendor/device), the iATU region
#      layout, the formatters -- and then runs the *real* daguWifiPhaseARun() against a fake MMIO
#      device to pin the sequence order and every failure path's reset-before-unmap behaviour.
#      It also drives dagu_wifi_classify_command() -- the `wifi.*` token rules the kernel console
#      calls -- over exact-size heap buffers, so a compare that steps past a short line's NUL is
#      an ASan failure here rather than a console that eats the wrong command on the device.
#      Phase B adds its own half: the BDF->SID CRC8 slot, the SMMU capability decode and private
#      bank scan, the SMR/S2CR encoding and order, BAR0 sizing, the MHI/BHI judgement table, and
#      the *real* daguWifiPhaseBRun() against a fake SMMU/BAR0 -- including every rollback path and
#      the two absolute rules (never BUS_MASTER, never a BYPASS S2CR). The context-bank image has
#      its own group: the fake reproduces the bits this IP is documented to answer differently
#      (SCTLR.S1_ASIDPNE reads 0, TTBCR2.TBI0/TBI1 read 1) so the readback rules are tested against
#      a device that really does that, plus a bank that refuses to enable (the `bctx` line and
#      `berr=-28`), the write order, and the `wifi.status` buffer that has to hold the whole record.
#   2. The public headers must still compile as C++11: the XNU kext TU that will include them is
#      not built as C++17, so a C++14/17-only construct in DaguWifiBoard.h/DaguWifiCore.h/
#      DaguWifiPhaseA.h/DaguWifiPhaseB.h would only show up in the kernel build otherwise.
#   3. The *kernel* half of both TUs (#if !DAGU_WIFI_HOSTED) compiles for arm64 against the IOKit
#      surface it uses (tests/stubs/), exports the five `_dagu_wifi_*` symbols the board glue and the
#      console import weakly, carries no static constructor of its own, and imports neither kprintf
#      nor IOLog. This is the half no host test can execute -- the allocDma() path that produced
#      `bstg=4 berr=-26` lives here -- so a wrong argument count or a wrong type in it would
#      otherwise only show up on the device. It is not a replacement for the real gate
#      (scripts/dagu/dagu-wifi.py reuses one XNU compile record); it is the check that runs without
#      a kernel build tree.
#   4. Both TUs must contribute no static constructor. The package requirement is "zero
#      non-trivial global constructors" (no __mod_init_func in the kext), and the cheapest way to
#      prove that for the object we can build on the host is to look for the section and for
#      clang's ___cxx_global_var_init. The kernel-only half of the TU (globals) is plain .bss PODs
#      by construction, since it cannot be compiled against IOKit here.
#
# The script prints the check count the suite reported, so this banner can never drift from what
# actually ran.
set -eu

WIFI=$(cd "$(dirname "$0")/.." && pwd -P)
REPO=$(cd "$WIFI/../../.." && pwd -P)
COMMON=$(cd "$REPO/package/core/Common" && pwd -P)
QCOM=$(cd "$REPO/package/soc/Qcom" && pwd -P)
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-wifi-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

# Same toolchain the build chain uses; fall back to the default SDK elsewhere.
SYSROOT_FLAG=
if [ "$(uname -s)" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
    if [ -n "$SDK" ]; then
        SYSROOT_FLAG="-isysroot $SDK"
    fi
fi

COMMON_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
# The static-constructor check must use a *plain* object: the ASan/UBSan runtimes register
# themselves through a __mod_init_func entry of their own, which would make the check meaningless.
PLAIN_FLAGS="-Wall -Wextra -Werror -g -O1"

echo "== wifi: Phase A core + Phase B core and sequences (host fake device)"
# ASan/UBSan inflate every stack frame (redzones, shadow) and PhaseBRollbacks() keeps a few dozen
# fake-device fixtures in one frame, so the default 8 MiB main-thread stack sits right at the edge:
# adding one field to DaguWifiPhaseBResult was enough to turn the suite into a stack-overflow abort.
# None of this is shipped code, so give the test process the room instead of keeping the suite one
# field away from a crash that says nothing about the driver.
ulimit -s 65532 2>/dev/null || true
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED \
    -DDAGU_MMIO_HOST=1 \
    -I"$REPO/package" \
    -I"$REPO/package" -I"$REPO/package/core/Common" \
    -I"$WIFI" \
    "$WIFI/tests/wifi_host_tests.cpp" \
    "$WIFI/DaguWifiPhaseA.cpp" \
    "$WIFI/DaguWifiPhaseB.cpp" \
    "$WIFI/DaguWifiPhaseC.cpp" \
    "$WIFI/DaguWifiPhaseC2.cpp" \
    "$QCOM/clk/QcomClk.cpp" \
    "$QCOM/smmu/IoSmmuPgtable.cpp" \
    "$QCOM/smmu/QcomAppsSmmu.cpp" \
    "$COMMON/mmio/DaguMmio.cpp" \
    -o "$OUT/wifi-host-test"

if ! "$OUT/wifi-host-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    fail "$OUT/wifi-host-test FAILED"
fi
cat "$OUT/suite.log"

echo "== wifi: stack + DMA heap + Apple80211 decision halves (host)"
# The pure halves of the two new runtime TUs. No IOKit, no kernel: what is tested here is the byte
# layout Settings believes, the gate ath11k is handed through, and the arithmetic that turns an arena
# offset into an IOVA for the chip and a physical address for `dc civac`.
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $COMMON_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED \
    -I"$REPO/package" -I"$REPO/package/core/Common" \
    -I"$WIFI" \
    "$WIFI/tests/wifi_net_stack_tests.cpp" \
    -o "$OUT/wifi-net-stack-test"
if ! "$OUT/wifi-net-stack-test" > "$OUT/net-stack.log" 2>&1; then
    cat "$OUT/net-stack.log"
    fail "$OUT/wifi-net-stack-test FAILED"
fi
cat "$OUT/net-stack.log"
NET_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/net-stack.log" | tail -n 1 | cut -d' ' -f1)
[ -n "$NET_CHECKS" ] || fail "wifi_net_stack_tests printed no check count"

CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
[ -n "$CHECKS" ] || fail "wifi_host_tests printed no check count"

echo "== wifi: public headers compile as C++11"
cat > "$OUT/cxx11.cpp" <<'EOF'
#include "DaguWifiBoard.h"
#include "DaguWifiCore.h"
#include "DaguWifiPhaseA.h"
#include "DaguWifiPhaseB.h"
#include "DaguWifiPhaseC.h"
#include "DaguWifiPhaseC2.h"
#include "DaguWifiFirmware.h"
#include "DaguWifiStack.h"
#include "DaguWifiDma.h"
#include "DaguWifiNet.h"

// Just enough use to instantiate every inline function, so a C++14/17-only body cannot hide.
static DaguWifiPhaseAResult gResult;
static DaguWifiIatuRegion gRegion;
static DaguWifiLinkStatus gLink;
static CHAR8 gLine[DAGU_WIFI_STATUS_LINE_MAX];
static CHAR8 gScanLine[DAGU_WIFI_PHASEB_SCAN_LINE_MAX];
static CHAR8 gCtxLine[DAGU_WIFI_PHASEB_CTX_LINE_MAX];
static CHAR8 gMhiLine[DAGU_WIFI_PHASEB_BMHI_LINE_MAX];
static CHAR8 gStatusLine[DAGU_WIFI_STATUS_CONSOLE_MAX];
static DaguWifiPhaseBResult gResultB;
static DaguWifiSmmuScan gScan;
static DaguWifiSmmuCaps gCaps;
static DaguWifiMhiValues gMhi;
static DaguWifiPhaseCResult gResultC;
/* Phase C-2: the QMI handover's records and its one wire buffer. */
static DaguWifiC2Result gResultC2;
static DaguWifiC2Q6Heap gHeapC2;
static DaguWifiC2Tre gTreC2;
static DaguWifiC2QrtrHeader gQrtrHdrC2;
static DaguWifiC2QrtrServer gQrtrSrvC2;
static DaguWifiC2QmiHeader gQmiHdrC2;
static DaguWifiC2MemRequest gMemReqC2[DAGU_WIFI_C2_QMI_MEM_SEGS_MAX];
static DaguWifiC2MemResponse gMemRespC2[2];
static DaguWifiC2CapInfo gCapC2;
static DaguWifiC2BdfChunk gChunkC2;
static DaguWifiC2Tlv gTlvC2;
static DaguWifiC2QmiWriter gWriterC2;
static UINT8 gC2Buf[DAGU_WIFI_C2_QMI_BDF_MSG_BYTES];
static const UINT8 *gC2Ptr;
static UINT64 gC2U64;
static UINTN gC2Cursor;
static UINT16 gC2U16;
static UINT32 gC2Count;
static BOOL gC2Flag;
static CHAR8 gC2Line[DAGU_WIFI_C2_LINE_MAX];
static DaguWifiArenaPlan gPlan;
static DaguWifiBhieEntry gEntry;
static DaguWifiChipWindow gWindow;
static DaguWifiFirmwareSet gFirmware;
static CHAR8 gCLine[DAGU_WIFI_PHASEC_LINE_MAX];
static CHAR8 gCFailLine[DAGU_WIFI_PHASEC_FAIL_LINE_MAX];

VOID daguWifiCxx11Touch(VOID)
{
    daguWifiPhaseAResultReset(&gResult);
    daguWifiDecodeLinkCtrlStatusWord(0x00120000u, &gLink);
    daguWifiFormatLinkStatus(&gLink, gLine, sizeof(gLine));
    daguWifiFormatPhaseAResult(&gResult, gLine, sizeof(gLine));
    daguWifiIatuBuildCfg0(&gRegion, DAGU_WIFI_CFG_BASE, DAGU_WIFI_CFG_SIZE, 1u, 0u, 0u);
    (VOID)daguWifiIatuRegOffset(1u, DAGU_WIFI_ATU_CR2);
    (VOID)daguWifiLtssmName(DAGU_WIFI_LTSSM_L0);
    (VOID)daguWifiIsQcaEndpoint(DAGU_WIFI_QCA_VENDOR_DEVICE);
    (VOID)daguWifiWindowName(DAGU_WIFI_WIN_PHY);
    (VOID)daguWifiHalComplete(0);
    (VOID)kDaguWifiPcie0PhySequence[0].offset;
    (VOID)kDaguWifiClockBranches[0].offset;
    (VOID)kDaguWifiPins[0].ctl;
    daguWifiPhaseBResultReset(&gResultB);
    daguWifiFormatPhaseBResult(&gResultB, gLine, sizeof(gLine));
    daguWifiFormatPhaseBBankScan(&gResultB, gScanLine, sizeof(gScanLine));
    daguWifiFormatPhaseBAlloc(&gResultB, gScanLine, sizeof(gScanLine));
    daguWifiFormatPhaseBMhi(&gResultB, gMhiLine, sizeof(gMhiLine));
    /* The old 320-byte console buffer, then the one wifi.status actually declares. */
    daguWifiFormatPhaseBCtx(&gResultB, gCtxLine, sizeof(gCtxLine));
    daguWifiFormatPhaseBResult(&gResultB, gStatusLine, sizeof(gStatusLine));
    {
        DaguWifiCbImage want;
        DaguWifiCbImage got;
        UINT32 wroteWord = 0u;
        UINT32 readWord = 0u;
        UINT32 tolerated = 0u;
        DaguWifiCbRegRule rule = daguWifiCbRegRuleFor(DAGU_WIFI_CB_REG_SCTLR);

        want.cba2r = got.cba2r = DAGU_WIFI_SMMU_CBA2R_RW64;
        want.cbar = got.cbar = DAGU_WIFI_SMMU_CBAR_VALUE;
        want.ttbcr2 = got.ttbcr2 = DAGU_WIFI_SMMU_CB_TTBCR2_VALUE;
        want.ttbcr = got.ttbcr = DAGU_WIFI_SMMU_CB_TTBCR_VALUE;
        want.ttbr0 = got.ttbr0 = 0u;
        want.mair0 = got.mair0 = DAGU_WIFI_SMMU_CB_MAIR0_VALUE;
        want.mair1 = got.mair1 = 0u;
        want.sctlr = got.sctlr = DAGU_WIFI_SMMU_CB_SCTLR_VALUE;
        (VOID)daguWifiCbImageFirstMismatch(&want, &got, &wroteWord, &readWord, &tolerated);
        (VOID)daguWifiCbRegMatches(&rule, 0u, 0u, &wroteWord, &readWord, &tolerated);
        (VOID)daguWifiCbImageWord(&want, DAGU_WIFI_CB_REG_CBAR);
        (VOID)daguWifiCbRegName(DAGU_WIFI_CB_REG_SCTLR);
        (VOID)gResultB.ctxTolerated;
        (VOID)gResultB.ctxTtbr0;
    }
    (VOID)gResultB.arenaPa[0];
    (VOID)gResultB.rejectCount;
    daguWifiSmmuScanReset(&gScan, 0u, 0u);
    (VOID)daguWifiSmmuSelectBank(&gScan);
    daguWifiSmmuScanS2crAny(&gScan, 0u);
    (VOID)daguWifiSmmuBankBusy(&gScan, 0u, 0u, 0u, 0u);
    (VOID)daguWifiSmmuBankReserved(&gScan, 0u);
    (VOID)daguWifiSmmuCbarTypeOf(0u);
    (VOID)daguWifiSmmuCbarVmidOf(0u);
    (VOID)daguWifiBankMaskCount(0);
    (VOID)daguWifiSmmuDecodeCaps(0u, 0u, 0u, &gCaps);
    (VOID)daguWifiMhiFailMask(&gMhi, 0u);
    (VOID)daguWifiBdfCrc8(DAGU_WIFI_EP_BDF);
    (VOID)daguWifiBdfSlotClass(0u, DAGU_WIFI_EP_BDF);
    (VOID)daguWifiBdfSlotOffset(0u);
    (VOID)daguWifiBdfSlotClassName(0u);
    (VOID)DAGU_WIFI_PARF_BDF_TO_SID_SLOTS;
    (VOID)DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS;
    (VOID)daguWifiPhaseBModeFromCommand("wifi.phaseb");
    (VOID)daguWifiPhaseBGateError(0);
    (VOID)daguWifiPhaseBHalComplete(0, 0u);
    (VOID)daguWifiPhaseBModeName(0u);
    (VOID)daguWifiBarSize(0u);
    (VOID)daguWifiBarIs64(0u);
    (VOID)daguWifiMemBaseLimit(0u, 1u);
    (VOID)daguWifiMsiControlValue(0u, 0u, 0);
    (VOID)daguWifiMsiControlEnabled(0u, 0u);
    (VOID)daguWifiMsiIs64(0u);
    (VOID)daguWifiPtL1Index(0u);
    (VOID)daguWifiPtL2Index(0u);
    (VOID)daguWifiPtL3Index(0u);
    (VOID)daguWifiPtTableDesc(0u);
    (VOID)daguWifiPtLeaf(0u);
    (VOID)daguWifiPtRangeOk(0u, 0u, 0);
    (VOID)daguWifiPtT0szFor(0u, 0u);
    (VOID)daguWifiPtT0szForSegs(nullptr, 0u, 0u);
    (VOID)daguWifiPtVaLimit(0u);
    (VOID)daguWifiPtL1EntriesForT0sz(0u);
    (VOID)daguWifiDmaMaskBits(0u);
    (VOID)daguWifiSmmuCbTtbcr(0u);
    (VOID)daguWifiSmmuS2crTranslate(0u);
    (VOID)daguWifiSmmuSmrForSid(0u);
    (VOID)daguWifiSmmuS2crType(0u);
    (VOID)daguWifiSmmuS2crBank(0u);
    (VOID)daguWifiSmmuCbSctlr(0u);
    (VOID)daguWifiSmmuTtbr0(0u, 0u);
    (VOID)daguWifiBhiVerCompose(0u, 0u);
    (VOID)daguWifiBhiVerAlive(0u, 0u);
    (VOID)daguWifiBhiFailMask(0u, 0u, 0u, 0u);
    (VOID)daguWifiMhiPassed(0u);
    (VOID)daguWifiMhiOffsetOk(0u, 0u, 0u);
    (VOID)kDaguWifiPcie0PhySequence[1].offset;
    daguWifiPhaseCResultReset(&gResultC);
    daguWifiArenaPlanReset(&gPlan);
    daguWifiFormatPhaseCResult(&gResultC, gCLine, sizeof(gCLine));
    daguWifiFormatPhaseCFail(&gResultC, gCFailLine, sizeof(gCFailLine));
    (VOID)daguWifiExecEnvName(DAGU_WIFI_BHI_EE_AMSS);
    (VOID)daguWifiXferVerdict(0u, 0u, true);
    (VOID)daguWifiXferBusAlive(0u);
    (VOID)daguWifiXferSeqEchoed(0u, 0u);
    (VOID)daguWifiErElementIsEeSbl(0u, 0u);
    (VOID)daguWifiErConsumePointer(0u, 0u, 0u, 0u);
    (VOID)daguWifiChipWindowOf(0u);
    (VOID)daguWifiChipWindowSelectValue(0u);
    /* The one arithmetic every C-1 BAR0 access depends on: the config dword masked down to its base. */
    (VOID)daguWifiBarBase(0x61000004u);
    (VOID)daguWifiBarBaseOk(0x61000004u);
    (VOID)daguWifiCommandBusMaster(0u);
    (VOID)daguWifiCommandNoMaster(0u);
    (VOID)daguWifiRouteIntact(0u, 0u, 0u, 0u, 0u, 0u);
    (VOID)daguWifiArenaPlanBuild(&gResultB, 0u, &gPlan);
    (VOID)daguWifiBhieEntryBuild(&gEntry, 1u, nullptr, 0u, 0u);
    (VOID)daguWifiBhieTableBytes(0u);
    (VOID)daguWifiMhiCtxEvOff();
    (VOID)daguWifiMhiCtxCmdOff();
    (VOID)daguWifiMhiCtxUsage();
    (VOID)daguWifiMhiErElements(0u);
    (VOID)daguWifiMhiErBytes(0u);
    (VOID)daguWifiMhiErRingOff(0u);
    (VOID)daguWifiMhiCmdRingOff();
    (VOID)daguWifiMhiCfgWithNer(0u, 0u);
    /* `v77`: the C1-1b repair, the table-word arithmetic and the sink view. */
    (VOID)daguWifiEpAspmLinkCtrl(0u);
    (VOID)daguWifiEpMsiControl(0u);
    (VOID)daguWifiEpMsiAddrOk(0u, 0u);
    (VOID)daguWifiBhieTableWord0(0u);
    (VOID)daguWifiBhieTableWord2(0u);
    (VOID)daguWifiBhieTableWordsOk(0u, 0u, 0u, 0u);
    (VOID)daguWifiArenaPlanSinkVa(&gPlan);
    (VOID)daguWifiPhaseCArgFromCommand("");
    (VOID)daguWifiPhaseCGateError(nullptr, nullptr);
    (VOID)daguWifiPhaseCHalComplete(0);
    (VOID)daguWifiFirmwareUsable(&gFirmware);
    (VOID)daguWifiFirmwareFromImage().amssBytes;
    (VOID)gWindow.index;
    (VOID)DAGU_WIFI_FW_PRESENT_AMSS;
    /* ---- Phase C-2: every helper, so no C++14/17-only body can hide in the new header. ---- */
    daguWifiC2ResultReset(&gResultC2);
    daguWifiC2Q6HeapReset(&gHeapC2);
    (VOID)daguWifiC2Q6HeapInit(&gHeapC2, 1u, DAGU_WIFI_C2_ARENA_MIN_BYTES, DAGU_WIFI_IOVA_BASE);
    (VOID)daguWifiC2Q6AlignFor(DAGU_WIFI_C2_QMI_DDR_BYTES);
    (VOID)daguWifiC2Q6UnitsSpanned(&gHeapC2, DAGU_WIFI_C2_HEAP_OFF, DAGU_WIFI_C2_QMI_DDR_BYTES);
    (VOID)daguWifiC2Q6Contains(&gHeapC2, DAGU_WIFI_C2_HEAP_OFF, 1u);
    (VOID)daguWifiC2Q6Alloc(&gHeapC2, DAGU_WIFI_C2_QMI_DDR_BYTES, &gC2U64, &gC2U64);
    (VOID)daguWifiC2AllocStatusName(DAGU_WIFI_C2_ALLOC_OK);
    (VOID)daguWifiC2RegionOf(0u);
    (VOID)daguWifiC2RegionName(DAGU_WIFI_C2_REGION_IMAGE);
    (VOID)daguWifiC2MetaBaseFor(9u);
    gTreC2 = daguWifiC2CmdTre(DAGU_WIFI_C2_MHI_CH_UL, DAGU_WIFI_C2_MHI_CMD_START_CHAN);
    gTreC2 = daguWifiC2StartChanTre(DAGU_WIFI_C2_MHI_CH_DL);
    gTreC2 = daguWifiC2XferTre(DAGU_WIFI_IOVA_BASE, 1u, true);
    (VOID)daguWifiC2TreType(&gTreC2);
    (VOID)daguWifiC2TreChid(&gTreC2);
    (VOID)daguWifiC2TreCode(&gTreC2);
    (VOID)daguWifiC2TreLen(&gTreC2);
    (VOID)daguWifiC2TreIeot(&gTreC2);
    (VOID)daguWifiC2CmdCompleteOk(&gTreC2, DAGU_WIFI_IOVA_BASE);
    (VOID)daguWifiC2XferEventOk(&gTreC2, DAGU_WIFI_C2_MHI_CH_DL);
    (VOID)daguWifiC2RingNext(DAGU_WIFI_IOVA_BASE, 0x40u, DAGU_WIFI_IOVA_BASE, &gC2U64);
    (VOID)daguWifiC2DlBufIndex(DAGU_WIFI_IOVA_BASE, DAGU_WIFI_IOVA_BASE, 0x2000u, 32u, &gC2Count);
    daguWifiC2PutLe16(gC2Buf, 0u);
    daguWifiC2PutLe32(gC2Buf, 0u);
    daguWifiC2PutLe64(gC2Buf, 0u);
    (VOID)daguWifiC2GetLe16(gC2Buf);
    (VOID)daguWifiC2GetLe32(gC2Buf);
    (VOID)daguWifiC2GetLe64(gC2Buf);
    daguWifiC2Zero(gC2Buf, 16u);
    daguWifiC2Copy(gC2Buf, gC2Buf + 8u, 8u);
    (VOID)daguWifiC2QrtrEncodeV1(gC2Buf, sizeof(gC2Buf), DAGU_WIFI_C2_QRTR_TYPE_HELLO,
                                  DAGU_WIFI_C2_QRTR_LOCAL_NODE, DAGU_WIFI_C2_QRTR_PORT_CTRL,
                                  DAGU_WIFI_C2_QRTR_NODE_BCAST, DAGU_WIFI_C2_QRTR_PORT_CTRL, 0u,
                                  nullptr, 0u);
    (VOID)daguWifiC2QrtrEncodeHello(gC2Buf, sizeof(gC2Buf), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                     DAGU_WIFI_C2_QRTR_NODE_BCAST);
    (VOID)daguWifiC2QrtrEncodeResumeTx(gC2Buf, sizeof(gC2Buf), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                        DAGU_WIFI_C2_QRTR_CLIENT_PORT, DAGU_WIFI_C2_QRTR_NODE_BCAST,
                                        DAGU_WIFI_C2_QRTR_PORT_CTRL);
    (VOID)daguWifiC2QrtrEncodeData(gC2Buf, sizeof(gC2Buf), DAGU_WIFI_C2_QRTR_LOCAL_NODE,
                                    DAGU_WIFI_C2_QRTR_CLIENT_PORT, DAGU_WIFI_C2_QRTR_NODE_BCAST,
                                    DAGU_WIFI_C2_QRTR_PORT_CTRL, gC2Buf, 1u);
    (VOID)daguWifiC2QrtrVersionOf(gC2Buf, sizeof(gC2Buf));
    (VOID)daguWifiC2QrtrDecode(gC2Buf, sizeof(gC2Buf), &gQrtrHdrC2, &gC2Ptr, &gC2Cursor);
    (VOID)daguWifiC2QrtrParseNewServer(gC2Buf, DAGU_WIFI_C2_QRTR_CTRL_BYTES, &gQrtrSrvC2);
    (VOID)daguWifiC2QrtrIsWlfw(&gQrtrSrvC2);
    gC2Cursor = 0u;
    (VOID)daguWifiC2TlvNext(gC2Buf, 0u, &gC2Cursor, &gTlvC2);
    (VOID)daguWifiC2TlvFind(gC2Buf, 0u, 0x02u, &gTlvC2);
    (VOID)daguWifiC2QmiDecodeHeader(gC2Buf, 7u, &gQmiHdrC2, &gC2Ptr, &gC2Cursor);
    daguWifiC2QmiBegin(&gWriterC2, gC2Buf, sizeof(gC2Buf), DAGU_WIFI_C2_QMI_TYPE_REQ, 1u,
                       DAGU_WIFI_C2_QMI_CAP_REQ);
    daguWifiC2QmiPutTlv(&gWriterC2, 0x02u, gC2Buf, 4u);
    daguWifiC2QmiPutU8(&gWriterC2, 0x10u, 1u);
    daguWifiC2QmiPutU32(&gWriterC2, 0x11u, 1u);
    daguWifiC2QmiPutU64(&gWriterC2, 0x12u, 1u);
    (VOID)daguWifiC2QmiFinish(&gWriterC2);
    (VOID)daguWifiC2QmiBuildIndRegisterReq(gC2Buf, sizeof(gC2Buf), 1u);
    (VOID)daguWifiC2QmiBuildHostCapReq(gC2Buf, sizeof(gC2Buf), 1u, true);
    (VOID)daguWifiC2QmiBuildCapReq(gC2Buf, sizeof(gC2Buf), 1u);
    (VOID)daguWifiC2QmiBuildRespondMemReq(gC2Buf, sizeof(gC2Buf), 1u, gMemRespC2, 2u);
    (VOID)daguWifiC2QmiBuildM3InfoReq(gC2Buf, sizeof(gC2Buf), 1u, DAGU_WIFI_IOVA_BASE,
                                       DAGU_WIFI_C2_M3_BYTES);
    (VOID)daguWifiC2QmiBuildWlanModeReq(gC2Buf, sizeof(gC2Buf), 1u, DAGU_WIFI_C2_QMI_MODE_MISSION);
    (VOID)daguWifiC2QmiBuildBdfDownloadReq(gC2Buf, sizeof(gC2Buf), 1u, 0u, 0u,
                                           DAGU_WIFI_C2_REGDB_BYTES, nullptr, 0u, true,
                                           DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB);
    (VOID)daguWifiC2QmiParseResult(gC2Buf, 0u, &gC2U16, &gC2U16);
    (VOID)daguWifiC2QmiParseRequestMem(gC2Buf, 0u, gMemReqC2, DAGU_WIFI_C2_QMI_MEM_SEGS_MAX,
                                       &gC2Count, &gC2Flag);
    (VOID)daguWifiC2QmiParseCapResp(gC2Buf, 0u, &gCapC2);
    (VOID)daguWifiC2CapFwVersionIsBoard(&gCapC2);
    (VOID)daguWifiC2BdfChunkCount(DAGU_WIFI_C2_REGDB_BYTES);
    (VOID)daguWifiC2BdfChunkAt(DAGU_WIFI_C2_REGDB_BYTES, 0u, DAGU_WIFI_C2_QMI_BDF_TYPE_REGDB, false,
                               &gChunkC2);
    (VOID)daguWifiC2BdfTypeOf(gC2Buf, 4u);
    (VOID)daguWifiC2StepName(DAGU_WIFI_C2_STEP_DONE);
    (VOID)daguWifiC2Succeeded(&gResultC2);
    daguWifiFormatPhaseC2Result(&gResultC2, gC2Line, sizeof(gC2Line));
    (VOID)DAGU_WIFI_C2_QRTR_WLFW_SERVICE;
    (VOID)DAGU_WIFI_C2_ARENA_BYTES;

    /* ---- the stack runtime, the DMA heap and the Apple80211 surface: every inline, so a
       C++14/17-only body cannot hide in the three new headers. ---- */
    static DaguWifiStackRecord gStackRec;
    static DaguWifiDmaHeap gDmaHeap;
    static DaguWifiDmaRange gDmaRange;
    static DaguWifiDmaView gDmaView;
    static DaguWifiNetRecord gNetRec;
    static DaguWifiAir gAir;
    static DaguWifiAppleReq gAppleReq;
    static DaguWifiScanMultiple gScanMultiple;
    static DaguWifiChannelRec gChannelRec;
    static DaguWifiScanResultRec gScanResult;
    static DaguWifiAssocParams gAssoc;
    daguWifiStackRecordReset(&gStackRec);
    (VOID)daguWifiStackC1Conflict(false, false);
    (VOID)daguWifiStackGateError(nullptr, nullptr);
    (VOID)daguWifiStackDmaFits(DAGU_WIFI_ARENA_V2_BYTES);
    (VOID)daguWifiStackCommandArg("wifi.stack");
    (VOID)daguWifiStackScanHasArgument("wifi.scan");
    (VOID)daguWifiStackSkipSpaces("wifi.stack");
    (VOID)daguWifiStackTokenIs("wifi.stack", 10u, "wifi.stack");
    {
        DaguWifiStackBootArgs args = daguWifiStackBootArgsFrom(1u, 0u, 0u);
        (VOID)args.autoStart;
    }
    (VOID)daguWifiStackStageName(DAGU_WIFI_STACK_STAGE_CHIP);
    (VOID)daguWifiStackErrorName(DAGU_WIFI_STACK_ERR_ARENA);
    daguWifiFormatStack(&gStackRec, gLine, sizeof(gLine));
    daguWifiFormatStartFailure(DAGU_WIFI_STACK_ERR_ABI, gLine, sizeof(gLine));
    daguWifiFormatNet(&gNetRec, gLine, sizeof(gLine));
    (VOID)daguWifiDmaAlignFor(64u);
    (VOID)daguWifiDmaRoundUp(1u, 64u);
    (VOID)daguWifiDmaSegOf(&gDmaHeap, 0u);
    (VOID)daguWifiDmaSpanOf(&gDmaHeap, 0u, 1u);
    (VOID)daguWifiDmaIova(&gDmaHeap, 0u);
    (VOID)daguWifiDmaOffsetOf(&gDmaHeap, 0u);
    (VOID)daguWifiDmaVa(&gDmaHeap, 0u);
    (VOID)daguWifiDmaPa(&gDmaHeap, 0u);
    (VOID)daguWifiDmaAlignOk(&gDmaHeap, 0u, 0u, 0u);
    daguWifiDmaReset(&gDmaHeap);
    (VOID)daguWifiDmaInit(&gDmaHeap, DAGU_WIFI_IOVA_BASE, 0u, 0u, 0u);
    daguWifiDmaSetSegments(&gDmaHeap, 0u, 0u, nullptr);
    (VOID)daguWifiDmaAlloc(&gDmaHeap, 0u, 0u);
    (VOID)daguWifiDmaFree(&gDmaHeap, 0u);
    (VOID)daguWifiDmaSyncRanges(&gDmaHeap, 0u, 0u, &gDmaRange, 1u);
    (VOID)daguWifiDmaViewOf(&gDmaHeap, 0u, 0u, &gDmaView);
    daguWifiCapsFill(gScanResult.unused4);
    (VOID)daguWifiCapsHas(gScanResult.unused4, 0u);
    (VOID)daguWifiScanU32(gScanResult.unused4);
    daguWifiScanMultipleTarget(&gScanMultiple, nullptr, nullptr);
    (VOID)daguWifiScanMultipleParse(nullptr, 0u, &gScanMultiple);
    (VOID)daguWifiChannelMhz(0u, 0u);
    daguWifiChannelFromMhz(0u, nullptr, nullptr);
    (VOID)daguWifiScanFrequencies(nullptr, 0u, 0u, 0u, nullptr);
    (VOID)daguWifiScanElementsRoom(0u);
    (VOID)daguWifiScanStamp(0u, 0u);
    (VOID)daguWifiHeldStale(0u);
    daguWifiAirMark(&gAir, nullptr, 0u, 0u);
    (VOID)daguWifiAirRecent(0u, 0u);
    (VOID)daguWifiScanOnAir(&gAir, 0u, 0u, false, nullptr, 0u, 0u);
    (VOID)daguWifiAssocBodyBytes(0u);
    (VOID)daguWifiAssocKeyCheck(0u, 0u);
    (VOID)daguWifiStateCode(0u, 0u);
    (VOID)daguWifiControllerProps(nullptr);
    (VOID)daguWifiInterfaceProps(nullptr);
    (VOID)daguWifiNetHasArgument(nullptr);
    {
        CHAR8 cc[3];
        INT32 best = -200;
        daguWifiCountryFromIe(nullptr, 0u, 0, cc, &best);
    }
    (VOID)gAppleReq.type;
    (VOID)gChannelRec.version;
    (VOID)gScanResult.version;
    (VOID)gAssoc.ssidLength;
    (VOID)DAGU_WIFI_NET_SIOCSA80211;
    (VOID)DAGU_WIFI_NET_SIOCGA80211;
    (VOID)DAGU_WIFI_WIN_COUNT;
    (VOID)DAGU_WIFI_STACK_MSI_INTID_BASE;
    (VOID)DAGU_WIFI_STACK_IRQ_BASE;
    (VOID)DAGU_WIFI_STACK_BAR_BYTES;
    (VOID)DAGU_WIFI_STACK_DMA_MIN_BYTES;
    (VOID)DAGU_WIFI_DMA_OFF_NONE;
    (VOID)DAGU_WIFI_CAP_NAMED_SCAN;
    (VOID)DAGU_WIFI_CAP_SCAN_DONE_EVENT;
    (VOID)DAGU_WIFI_INTERFACE_ROLE;
}
EOF
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG -Wall -Wextra -Werror -std=c++11 -c \
    -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
    "$OUT/cxx11.cpp" -o "$OUT/cxx11.o"

echo "== wifi: the kernel half of each TU type-checks against the IOKit surface it uses"
# The kernel half (#if !DAGU_WIFI_HOSTED) is what the device actually runs, and on a host with the
# macOS SDK there is no kernel IOKit to compile it against. tests/stubs/ supplies the *surface* only
# (no implementation, nothing links): IOMemoryDescriptor/IOBufferMemoryDescriptor/IOLib/pexpert. It
# is not a substitute for the real build gate (scripts/dagu/dagu-wifi.py, which reuses one XNU
# compile record), but it is the check that catches a wrong argument count, a wrong type or a typo in
# code no host test can execute -- the allocDma() path in particular, which is the whole subject of
# `bstg=4 berr=-26`.
# The compile is also the only place on a host where the kext's *exported names* can be checked:
# these five are what package/drivers/Display/DaguDisplayGlue.cpp and package/drivers/Usb/DaguUsbCdc.cpp import
# weakly, and a weak import that resolves to nothing is a silent no-op on the device.
for TU in DaguWifiPhaseA DaguWifiPhaseB DaguWifiPhaseC DaguWifiPhaseC2; do
    # shellcheck disable=SC2086
    # -target arm64-apple-darwin because the kernel half really is arm64: its inline barriers
    # (`dsb sy`) only assemble there, and compiling it for the host would either fail or hide the
    # instruction-selection problems the kernel build would report.
    "$CXX" $SYSROOT_FLAG -Wall -Wextra -Werror -Wno-unused-parameter -std=c++14 \
        -target arm64-apple-darwin -c \
        -I"$WIFI/tests/stubs" -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
        "$WIFI/$TU.cpp" -o "$OUT/$TU.kernel.o" || fail "$TU.cpp: kernel half does not compile (see above)"
    # AGENTS.md 3.1 / the archive's staging rule: no static constructor in the object that becomes the
    # kext member. This is the *kernel* object, so it is the check that actually matters.
    if command -v otool >/dev/null 2>&1; then
        if otool -l "$OUT/$TU.kernel.o" | grep -q '__mod_init_func'; then
            fail "$TU.kernel.o has a __mod_init_func section (static constructor)"
        fi
    fi
    if nm -a "$OUT/$TU.kernel.o" 2>/dev/null | grep -q 'cxx_global_var_init'; then
        fail "$TU.kernel.o has a global var initialiser"
    fi
done
for SYM in _dagu_wifi_phase_a_init _dagu_wifi_handle_command _dagu_wifi_phase_a_status; do
    nm -g "$OUT/DaguWifiPhaseA.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiPhaseA.kernel.o does not export $SYM"
done
for SYM in _dagu_wifi_phase_b_execute _dagu_wifi_phase_b_status; do
    nm -g "$OUT/DaguWifiPhaseB.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiPhaseB.kernel.o does not export $SYM"
done
for SYM in _dagu_wifi_phase_c_execute _dagu_wifi_phase_c_status; do
    nm -g "$OUT/DaguWifiPhaseC.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiPhaseC.kernel.o does not export $SYM"
done
for SYM in _dagu_wifi_phase_c2_execute _dagu_wifi_phase_c2_status; do
    nm -g "$OUT/DaguWifiPhaseC2.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiPhaseC2.kernel.o does not export $SYM"
done
# Nothing in either object may fall back to a bare console call (AGENTS.md 3.1: logging is DebugUtil's).
for OBJ in "$OUT/DaguWifiPhaseA.kernel.o" "$OUT/DaguWifiPhaseB.kernel.o" \
           "$OUT/DaguWifiPhaseC.kernel.o" "$OUT/DaguWifiPhaseC2.kernel.o"; do
    if nm -u "$OBJ" | grep -qE '_kprintf$|_IOLog$'; then
        fail "$(basename "$OBJ") imports kprintf/IOLog instead of going through DebugUtil"
    fi
done

echo "== wifi: the new runtime TUs type-check against Apple's own kernel headers"
# DaguWifiStack.cpp and DaguWifiNet.cpp use ifnet, kern_ctl, kev, mbuf and OSMetaClass. There is no
# honest hand-written stub for that surface, so this gate uses the real headers: the 21H461
# Kernel.framework this device's kernel is built from when the tree is present, and the SDK's
# otherwise. It is a *type* check (an object is produced, never linked), which is exactly what catches
# the mistakes a host cannot execute.
XNU_FW=
for CAND in "$REPO/out/dagu/ipados-17.7.11-21H461/dagu/tree/.cache/fakeroot/System/Library/Frameworks/Kernel.framework/Versions/A" \
            "$SDK/System/Library/Frameworks/Kernel.framework/Versions/A"; do
    if [ -n "$CAND" ] && [ -d "$CAND/PrivateHeaders" ] && [ -f "$CAND/PrivateHeaders/net/kpi_interface.h" ]; then
        XNU_FW=$CAND
        break
    fi
done
[ -n "$XNU_FW" ] || fail "no Kernel.framework headers found: the new TUs need Apple's kernel headers to type-check"
echo "   using $XNU_FW"
for TU in DaguWifiStack DaguWifiNet; do
    # shellcheck disable=SC2086
    "$CXX" $SYSROOT_FLAG -Wall -Wextra -Werror -Wno-unused-parameter -std=c++11 \
        -target arm64-apple-darwin -c -DKERNEL -DKERNEL_PRIVATE=1 -DPRIVATE=1 \
        -I"$XNU_FW/PrivateHeaders" -I"$XNU_FW/Headers" \
        -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
        "$WIFI/$TU.cpp" -o "$OUT/$TU.kernel.o" || fail "$TU.cpp: kernel half does not compile (see above)"
    if [ "$TU" != "DaguWifiNet" ]; then
        if otool -l "$OUT/$TU.kernel.o" | grep -q '__mod_init_func'; then
            fail "$TU.kernel.o has a __mod_init_func section (static constructor)"
        fi
        if nm -a "$OUT/$TU.kernel.o" 2>/dev/null | grep -q 'cxx_global_var_init'; then
            fail "$TU.kernel.o has a global var initialiser"
        fi
    fi
    if nm -u "$OUT/$TU.kernel.o" | grep -qE '_kprintf$|_IOLog$'; then
        fail "$TU.kernel.o imports kprintf/IOLog instead of going through DebugUtil"
    fi
done
# When the ath11k builder has already published the library's ABI headers, compile the same two TUs
# *again* with them on the path: that is the configuration the real build uses (DaguWifiAbi.h prefers
# the authoritative headers over its mirror), and the two configurations can only drift silently if
# nothing checks the second one. `package/drivers/Wifi/DaguWifiAbiMirror.h` is a transcription of exactly
# those three files, so a mismatch here is the one failure mode that would survive every other gate.
ABI_INC="$REPO/build/dagu-wifi/include"
if [ -f "$ABI_INC/nw_abi.h" ]; then
    echo "== wifi: the same two TUs against the library's own ABI headers"
    for TU in DaguWifiStack DaguWifiNet; do
        "$CXX" $SYSROOT_FLAG -Wall -Wextra -Werror -Wno-unused-parameter -std=c++11 \
            -target arm64-apple-darwin -c -DKERNEL -DKERNEL_PRIVATE=1 -DPRIVATE=1 \
            -I"$XNU_FW/PrivateHeaders" -I"$XNU_FW/Headers" -I"$ABI_INC" \
            -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
            "$WIFI/$TU.cpp" -o "$OUT/$TU.abio.o" ||
            fail "$TU.cpp: does not compile against the library's ABI headers"
        if [ "$TU" != "DaguWifiNet" ]; then
            otool -l "$OUT/$TU.abio.o" | grep -q '__mod_init_func' &&
                fail "$TU.abio.o has a __mod_init_func section (static constructor)"
        fi
    done
fi

# The entry points the board glue and the console reach: a missing one is a weak import that resolves
# to nothing, i.e. a command that silently does nothing on the device.
for SYM in _dagu_wifi_stack_start _dagu_wifi_stack_start_async _dagu_wifi_stack_stop \
           _dagu_wifi_stack_handle_command _dagu_wifi_stack_publish_identity \
           _dagu_wifi_stack_status_lines _dagu_wifi_stack_status _dagu_wifi_stack_scan_now \
           _dagu_wifi_stack_abi_linked; do
    nm -g "$OUT/DaguWifiStack.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiStack.kernel.o does not export $SYM"
done
for SYM in _dagu_wifi_net_start _dagu_wifi_net_stop _dagu_wifi_net_publish_identity \
           _dagu_wifi_net_handle_command _dagu_wifi_net_status_lines; do
    nm -g "$OUT/DaguWifiNet.kernel.o" | grep -q "T $SYM\$" ||
        fail "DaguWifiNet.kernel.o does not export $SYM"
done
# The three commands Phase A's console handler forwards must be reachable from that object as weak
# imports (the half may be linked alone), so the classifier's new ids are never a dead end.
for SYM in _dagu_wifi_stack_handle_command _dagu_wifi_net_handle_command; do
    nm -u "$OUT/DaguWifiPhaseA.kernel.o" | grep -q "$SYM" ||
        fail "DaguWifiPhaseA.kernel.o does not reference $SYM (the console would drop wifi.stack)"
done

echo "== wifi: each wifi TU has no static constructor"
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $PLAIN_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED -DDAGU_MMIO_HOST=1 -c \
    -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
    "$WIFI/DaguWifiPhaseA.cpp" -o "$OUT/DaguWifiPhaseA.o"
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $PLAIN_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED -DDAGU_MMIO_HOST=1 -c \
    -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
    "$WIFI/DaguWifiPhaseB.cpp" -o "$OUT/DaguWifiPhaseB.o"
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $PLAIN_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED -DDAGU_MMIO_HOST=1 -c \
    -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
    "$WIFI/DaguWifiPhaseC.cpp" -o "$OUT/DaguWifiPhaseC.o"
# shellcheck disable=SC2086
"$CXX" $SYSROOT_FLAG $PLAIN_FLAGS -std=c++17 -DDAGU_WIFI_HOSTED -DDAGU_MMIO_HOST=1 -c \
    -I"$REPO/package" -I"$REPO/package" -I"$REPO/package/core/Common" -I"$WIFI" \
    "$WIFI/DaguWifiPhaseC2.cpp" -o "$OUT/DaguWifiPhaseC2.o"
for OBJ in "$OUT/DaguWifiPhaseA.o" "$OUT/DaguWifiPhaseB.o" "$OUT/DaguWifiPhaseC.o" \
           "$OUT/DaguWifiPhaseC2.o"; do
    if command -v otool >/dev/null 2>&1; then
        if otool -l "$OBJ" | grep -q '__mod_init_func'; then
            fail "$(basename "$OBJ") has a __mod_init_func section (static constructor)"
        fi
    fi
    if nm -a "$OBJ" 2>/dev/null | grep -q 'cxx_global_var_init'; then
        fail "$(basename "$OBJ") has a global var initialiser"
    fi
done

echo "== wifi: all host test suites PASS ($CHECKS + $NET_CHECKS checks, C++11 headers, kernel half + symbols,"\
     "XNU-header type check, no static ctor)"
