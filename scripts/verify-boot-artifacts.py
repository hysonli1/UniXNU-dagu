#!/usr/bin/env python3
"""Fail the build when a flashable artifact is missing something the boot needs.

Two of the payload's inputs are invisible to `unixnu build payload` and are silently
dropped on a rebuild:

  * `[ui]` -- payload.py writes only version/[boot]/[kits].  Without it the menu falls
    back to scale 5, where the portrait list fits three cards only
    (MaxRows = (1722 - 128 - 409 - 95) / 280 = 3) and the fourth entry (Tools) is never
    drawn.  scripts/inject-menu-ui.py exists only to put that table back.
  * `kernel.macho.trustcache` -- payload.py copies the trust cache only when
    --owner-trust-cache is passed.  Without it AMFI rejects the adhoc-signed launchd and
    dyld ("unsuitable CT policy 0 for this platform/device") and kills pid 1, which
    panics the boot before anything else can happen.  payload.json records the bundle's
    sha256 as trust_cache_sha256, so a null there is proof the file is absent.

Neither shows up in the build log, so both were only ever noticed on the device, after a
flash.  Running this as the last step of build-boot.sh and build-all.sh turns "forgot the
step" into a failed build.

Usage:
    verify-boot-artifacts.py [--device-dir DIR] [--scale N] [--skip-boot]
                             [--require-arg NAME=VALUE] [--no-sha]
Exit:
    0  every check passed
    1  at least one failed; the report names the command that fixes it
"""
import argparse
import hashlib
import importlib.util
import json
import os
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_DEVICE = 'out/dagu/ipados-17.7.11-21H461/dagu'
FAT_PAYLOADS = '::/EFI/UniXNU/Payloads'
TRUST_CACHE = FAT_PAYLOADS + '/kernel.macho.trustcache'


def load_injector():
    """inject-menu-ui.py has the mtools plumbing; reuse it instead of copying it."""
    spec = importlib.util.spec_from_file_location('inject_menu_ui', HERE / 'inject-menu-ui.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def human(count):
    value = float(count)
    for unit in ('B', 'KiB', 'MiB', 'GiB'):
        if value < 1024.0 or unit == 'GiB':
            return ('%d B' % count) if unit == 'B' else ('%.1f %s' % (value, unit))
        value /= 1024.0
    return '%d B' % count


def main():
    parser = argparse.ArgumentParser(description='verify the flashable boot artifacts')
    parser.add_argument('--device-dir', default=os.environ.get('DEVICE_DIR') or DEFAULT_DEVICE,
                        help='the per-board build directory (default: %s)' % DEFAULT_DEVICE)
    parser.add_argument('--scale', type=int, default=int(os.environ.get('UI_SCALE') or 4),
                        help='menu scale the payload must carry (default: 4)')
    parser.add_argument('--skip-boot', action='store_true',
                        help='the caller did not rebuild boot.img; only warn if it is absent')
    parser.add_argument('--require-arg', action='append', default=[], metavar='NAME=VALUE',
                        help='a kernel argument the payload must carry (repeatable)')
    parser.add_argument('--no-sha', action='store_true', help='skip the checksums (faster)')
    args = parser.parse_args()

    device = Path(args.device_dir).resolve()
    kernel = device / 'kernel/kernel.macho'
    payload = device / 'payload/payload.img'
    report = device / 'payload/payload.json'
    boot = device / 'boot/boot.img'

    problems = []
    notes = []
    rows = []

    for path in (kernel, payload, report):
        if not path.is_file():
            problems.append('missing %s (the build did not get this far)' % path)
    if not boot.is_file():
        message = 'missing %s (run: scripts/build-boot.sh)' % boot
        (notes if args.skip_boot else problems).append(message)

    if problems:
        return finish(problems, notes, rows)

    try:
        meta = json.loads(report.read_text())
    except ValueError as error:
        return finish(['%s is not valid JSON: %s' % (report, error)], notes, rows)

    # --- 1. the owner trust cache, recorded and actually present -------------------------
    recorded = meta.get('trust_cache_sha256')
    trusted = bool(recorded)
    rows.append(('payload.json trust_cache_sha256', (recorded or 'null')[:16] + ('...' if recorded else ''),
                 'ok' if trusted else 'MISSING'))
    if not trusted:
        problems.append(
            'payload.json trust_cache_sha256 is null: this payload carries no '
            'kernel.macho.trustcache, so AMFI will reject the adhoc-signed launchd/dyld '
            '("unsuitable CT policy 0") and kill pid 1. Rebuild the payload through '
            'scripts/build-boot.sh, which passes --owner-trust-cache.')

    # `mdir` on a file path lists that one entry and stays ASCII; `mtype` would dump the
    # 62 KiB of binary into a text pipe and blow up on the first invalid UTF-8 byte.
    injector = load_injector()
    present = injector.run_mtools([injector.tool('mdir'), '-i', str(payload), TRUST_CACHE])
    inside = present.returncode == 0
    rows.append(('payload kernel.macho.trustcache', 'present' if inside else 'absent',
                 'ok' if inside else 'MISSING'))
    if trusted and not inside:
        problems.append('%s is not inside %s even though payload.json records a bundle; '
                        'rebuild the payload.' % (TRUST_CACHE, payload.name))

    # --- 2. the menu table -------------------------------------------------------------
    text = injector.read_toml(str(payload))
    ui = {}
    try:
        ui = tomllib.loads(text).get('ui') or {}
    except tomllib.TOMLDecodeError as error:
        problems.append('%s: the packed unixnu.toml is not valid TOML: %s' % (payload.name, error))
    scale = ui.get('scale')
    rows.append(('payload [ui] scale', str(scale) if scale is not None else 'absent',
                 'ok' if scale == args.scale else 'WRONG'))
    if scale is None:
        problems.append(
            '[ui] is absent from the packed unixnu.toml: the menu falls back to scale 5, '
            'where only three of the four cards fit and Tools is never drawn. Run: '
            'scripts/inject-menu-ui.py --payload %s --scale %d' % (payload, args.scale))
    elif scale != args.scale:
        problems.append('[ui] scale is %s, expected %d. Run: scripts/inject-menu-ui.py '
                        '--payload %s --scale %d' % (scale, args.scale, payload, args.scale))

    # --- 3. the kernel arguments -------------------------------------------------------
    line = meta.get('kernel_args') or ''
    arguments = line.split() if isinstance(line, str) else list(line)
    missing = [item for item in args.require_arg if item not in arguments]
    rows.append(('payload kernel_args', '%d args' % len(arguments), 'ok' if not missing else 'INCOMPLETE'))
    if not arguments:
        notes.append('payload kernel_args is empty; an image with no arguments prints nothing '
                     'from any probe (every gate defaults to 0 and returns silently)')
    for item in missing:
        problems.append('kernel argument %s is not in the payload (has: %s). Add it to '
                        'UniXNU/unixnu.local.toml [build] kernel_args or to board.toml.'
                        % (item, line))

    # --- 4. the artifacts themselves ---------------------------------------------------
    for path, label in ((kernel, 'kernel/kernel.macho'), (payload, 'payload/payload.img'),
                        (boot, 'boot/boot.img')):
        if not path.is_file():
            continue
        digest = '-' if args.no_sha else sha256_file(path)
        rows.append((label, '%s  %s' % (human(path.stat().st_size), digest[:32]), 'ok'))

    return finish(problems, notes, rows)


def finish(problems, notes, rows):
    width = max([len(row[0]) for row in rows] + [24])
    for name, value, state in rows:
        print('  %-*s  %-40s  %s' % (width, name, value, state))
    for note in notes:
        print('  note: %s' % note)
    if problems:
        print('')
        print('verify-boot-artifacts: %d problem(s)' % len(problems))
        for problem in problems:
            print('  x %s' % problem)
        return 1
    print('')
    print('verify-boot-artifacts: OK, the artifacts match what the device needs')
    return 0


if __name__ == '__main__':
    sys.exit(main())
