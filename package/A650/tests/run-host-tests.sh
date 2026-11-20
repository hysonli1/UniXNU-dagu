#!/bin/bash
# Host tests for the ported A650 GMU kit (package/A650).
#
# The reference project ships one host test per unit and each prints a PASS line.
# They are kept here so the port can be re-verified after any edit, without a device.
#
# Two of them cannot run on an x86_64 host: AdrenoHfi.c requires little-endian
# AArch64 because it uses dmb/dsb inline assembly for the HFI doorbell ordering.
# Those two run on the device instead, which is where the code actually executes.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
# The official AdrenoFirmware kit supplies the headers and the firmware planner.
AD=$(cd "$KIT/../../../UniXNU/kits/AdrenoFirmware" 2>/dev/null && pwd || true)
if [ -z "${AD:-}" ] || [ ! -f "$AD/AdrenoFirmware.h" ]; then
    echo "SKIP: official AdrenoFirmware kit not found under UniXNU/kits/AdrenoFirmware"
    exit 1
fi

# The GMU firmware this board ships, used by the regions test as its real image.
FW=$(cd "$KIT/../../../UniXNU/.cache/firmware/gpu/device" 2>/dev/null && pwd || true)

OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
fail=0

echo "=== A650GmuRegionsTests (no AArch64 requirement) ==="
if clang -I"$KIT" -I"$AD" -o "$OUT/regions" \
        "$HERE/A650GmuRegionsTests.c" "$KIT/A650GmuRegions.c" "$AD/AdrenoFirmware.c"; then
    # Without an argument the test exercises its synthetic cases; with one it also
    # plans the real firmware image.
    if [ -n "${FW:-}" ] && [ -f "$FW/a650_gmu.bin" ]; then
        "$OUT/regions" "$FW/a650_gmu.bin" || fail=1
    else
        "$OUT/regions" || fail=1
    fi
else
    echo "BUILD FAILED"; fail=1
fi

echo
echo "=== A650GmuTests / A650GmuPowerTests ==="
echo "SKIP: these need AdrenoHfi.c, which requires little-endian AArch64"
echo "      (it uses dmb/dsb inline assembly for HFI doorbell ordering)."
echo "      Run them on the device, or on an AArch64 host."

exit $fail
