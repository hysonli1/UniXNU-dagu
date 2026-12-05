#!/usr/bin/env python3
"""Prepare the Mu-Silicium checkout for a dagu firmware build.

Project-Silicium/Device-Binaries has no dagu directory, so the SM8250 QcomPkg DXE
drivers published for pipa (Xiaomi Pad 6, same SM8250-AC) are used. The daguPkg INFs
reference Binaries/dagu, so copy the pipa tree there once per checkout.

Run by the firmware step as a preflight script, with UNIXNU_UEFI set.
"""
import os
import shutil
import sys
from pathlib import Path

REQUIRED = [
    'QcomPkg/Drivers/UFSDxe/UFSDxe.inf',
    'QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf',
    'QcomPkg/Drivers/ClockDxe/ClockDxe.inf',
    'QcomPkg/Drivers/PmicDxe/PmicDxeLa.inf',
    'QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf',
    'QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf',
]


def main():
    uefi = os.environ.get('UNIXNU_UEFI')
    if not uefi:
        print('UNIXNU_UEFI is not set', file=sys.stderr)
        return 1
    root = Path(uefi)
    source = root / 'Binaries/pipa'
    target = root / 'Binaries/dagu'
    if not source.is_dir():
        print(f'{source} missing: initialize the Binaries submodule first', file=sys.stderr)
        return 1
    if target.is_dir():
        print(f'Binaries/dagu present, keeping it')
    else:
        print('copying Binaries/pipa to Binaries/dagu (SM8250 QcomPkg drivers)')
        shutil.copytree(source, target)
    missing = [name for name in REQUIRED if not (target / name).is_file()]
    if missing:
        print('missing drivers: ' + ', '.join(missing), file=sys.stderr)
        return 1
    # dagu.dsc names dagu/AcpiTables.inf; the precompiled Kona tables live in the
    # Silicium-ACPI submodule under the pipa board, so prepare the dagu directory the
    # same way Binaries/dagu is prepared (copy once, keep any edited copy).
    acpi_source = root / 'Silicium-ACPI/Platforms/Xiaomi/pipa'
    acpi_target = root / 'Platforms/Xiaomi/dagu'
    if acpi_target.is_dir():
        print('Platforms/Xiaomi/dagu ACPI present, keeping it')
    elif acpi_source.is_dir():
        print('copying Silicium-ACPI/Platforms/Xiaomi/pipa to Platforms/Xiaomi/dagu (Kona ACPI tables)')
        shutil.copytree(acpi_source, acpi_target)
    if not (acpi_target / 'AcpiTables.inf').is_file():
        print(f'{acpi_target}/AcpiTables.inf missing: initialize Silicium-ACPI first', file=sys.stderr)
        return 1

    dtb = root / 'Resources/DTBs/dagu.dtb'
    if not dtb.is_file() or dtb.read_bytes()[:4] != b'\xd0\x0d\xfe\xed':
        print(f'{dtb} is missing or not a device tree', file=sys.stderr)
        return 1
    print(f'firmware inputs ready: Binaries/dagu ({len(list(target.rglob("*.inf")))} INF), DTB {dtb.stat().st_size} bytes')
    return 0


if __name__ == '__main__':
    sys.exit(main())
