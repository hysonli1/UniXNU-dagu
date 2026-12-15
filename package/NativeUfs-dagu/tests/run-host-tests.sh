#!/bin/sh
# Host unit tests for package/NativeUfs-dagu:
#   - SmmuTakeover.cpp: legacy SMMU planning + D1-4 non-cyclic DPU L1->L2->L3 page-table walk &
#     IoSmmuAudit + QcomAppsSmmu UFS bypass (D1-1/D1-2) + DPU TTBCR2=0x38011 & ACTLR=0x103 +
#     R2 MDSS scanout protection & fault rollback (ASan + UBSan).
#   - CompletionWait, TransferPoll, RootDiagnostics, RootPublication, RootWindowRead (ASan + UBSan).
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
UFS=$(cd "$HERE/.." && pwd -P)
PACKAGE=$(cd "$UFS/.." && pwd -P)
COMMON="$PACKAGE/Common"
MMIO="$COMMON/mmio"
SMMU="$PACKAGE/_Qcom/smmu"
CXX=${CXX:-clang++}
OUT=${TMPDIR:-/tmp}/dagu-native-ufs-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

CODESIGN_FLAG=""
SYSROOT_FLAG=""
if command -v xcrun >/dev/null 2>&1; then
    SDKROOT=$(xcrun --show-sdk-path)
    SYSROOT_FLAG="-isysroot $SDKROOT"
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
fi

INCS="-I$COMMON -I$MMIO -I$SMMU -I$PACKAGE"
SANITIZE_FLAGS="-Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -O1"

echo "== NativeUfs-dagu: build & run SmmuTakeover (ASan + UBSan)"
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $SANITIZE_FLAGS -std=c++17 $CODESIGN_FLAG \
    -DDAGU_MMIO_HOST \
    $INCS \
    "$HERE/SmmuTakeover.cpp" \
    "$SMMU/IoSmmuPgtable.cpp" \
    "$SMMU/QcomAppsSmmu.cpp" \
    "$MMIO/DaguMmio.cpp" \
    -o "$OUT/SmmuTakeover"
"$OUT/SmmuTakeover" > "$OUT/SmmuTakeover.log" 2>&1
cat "$OUT/SmmuTakeover.log"

SMMU_CHECKS=$(grep -o '[0-9][0-9]* checks' "$OUT/SmmuTakeover.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$SMMU_CHECKS" ]; then
    echo "NativeUfs-dagu: SmmuTakeover printed no check count" >&2
    exit 1
fi

for name in CompletionWait TransferPoll RootDiagnostics RootPublication RootWindowRead; do
    echo "== NativeUfs-dagu: build & run $name (ASan + UBSan)"
    # shellcheck disable=SC2086
    $CXX $SYSROOT_FLAG $SANITIZE_FLAGS -std=c++17 $CODESIGN_FLAG \
        -I"$COMMON" \
        "$HERE/$name.cpp" \
        -o "$OUT/$name"
    "$OUT/$name"
done

echo "PASS: $((SMMU_CHECKS + 5)) checks (NativeUfs-dagu host suite)"
