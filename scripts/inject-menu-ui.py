#!/usr/bin/env python3
"""Set the [ui] keys of the packed payload's unixnu.toml, reproducibly.

`unixnu build payload` writes only `version`, `[boot]`, `[kits]` and the entries
(scripts/unixnu/payload.py), so a board that needs a non-default menu scale has to
inject `[ui]` after every payload rebuild. The FAT image is regenerated each time,
so this must run again for each payload; `scripts/build-boot.sh` does both.

Why scale 4 for dagu: at the automatic scale 5 the portrait list fits three cards
only (MaxRows = (1722 - 128 - 409 - 95) / 280 = 3), so the fourth entry (Tools) is
never drawn. scale 4 shrinks the pitch to 221 px and four cards fit. See
_work/archive/MENU-LAYOUT.md.

Note on mtools: inheriting LC_CTYPE=UTF-8 from an SSH session makes the FAT lookup
case-sensitive and every path fails with "File ... not found", so mtools is always
run with LC_ALL=C.

Usage:
    inject-menu-ui.py --payload FILE [--scale N] [--set KEY=VALUE ...] [--show]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

FAT_TOML = '::/EFI/UniXNU/unixnu.toml'


def tool(name):
    path = shutil.which(name)
    if not path:
        raise SystemExit('inject-menu-ui: %s not found (install mtools)' % name)
    return path


def mtools_env():
    env = {key: value for key, value in os.environ.items()
           if not key.startswith('LC_') and key != 'LANG'}
    env['LC_ALL'] = 'C'
    return env


def run_mtools(args):
    return subprocess.run(args, capture_output=True, text=True, env=mtools_env())


def read_toml(payload):
    if not os.path.isfile(payload):
        raise SystemExit('inject-menu-ui: payload not found: %s' % payload)
    result = run_mtools([tool('mtype'), '-i', os.path.abspath(payload), FAT_TOML])
    if result.returncode != 0:
        raise SystemExit('inject-menu-ui: cannot read %s from %s: %s'
                         % (FAT_TOML, payload, (result.stderr or '').strip()))
    return result.stdout


def write_toml(payload, text):
    fd, temp = tempfile.mkstemp(suffix='.toml')
    try:
        with os.fdopen(fd, 'w') as stream:
            stream.write(text)
        result = run_mtools([tool('mcopy'), '-o', '-i', os.path.abspath(payload), temp, FAT_TOML])
        if result.returncode != 0:
            raise SystemExit('inject-menu-ui: mcopy failed: %s' % (result.stderr or '').strip())
    finally:
        os.unlink(temp)


def set_key(text, key, value):
    """Replace KEY in the [ui] table, or append the table (and the key) if absent."""
    lines = text.splitlines()
    start = None
    for index, line in enumerate(lines):
        if line.strip() == '[ui]':
            start = index
            break
    if start is None:
        while lines and not lines[-1].strip():
            lines.pop()
        lines.extend(['', '[ui]', '%s = %s' % (key, value)])
        return '\n'.join(lines) + '\n'
    end = len(lines)
    for index in range(start + 1, len(lines)):
        if lines[index].lstrip().startswith('['):
            end = index
            break
    pattern = re.compile(r'^\s*%s\s*=' % re.escape(key))
    for index in range(start + 1, end):
        if pattern.match(lines[index]):
            lines[index] = '%s = %s' % (key, value)
            return '\n'.join(lines) + '\n'
    lines.insert(start + 1, '%s = %s' % (key, value))
    return '\n'.join(lines) + '\n'


def main():
    parser = argparse.ArgumentParser(description='inject [ui] into a packed payload')
    parser.add_argument('--payload', required=True, help='payload.img to edit in place')
    parser.add_argument('--scale', type=int, default=4, help='menu scale (default 4)')
    parser.add_argument('--set', action='append', default=[], metavar='KEY=VALUE',
                        help='extra [ui] key, repeatable')
    parser.add_argument('--show', action='store_true', help='print the [ui] table and exit')
    args = parser.parse_args()

    text = read_toml(args.payload)
    if args.show:
        match = re.search(r'^\[ui\](.*?)(?=^\[|\Z)', text, re.S | re.M)
        print(match.group(0).rstrip() if match else '(no [ui] table)')
        return

    wanted = {'scale': args.scale}
    for item in args.set:
        if '=' not in item:
            raise SystemExit('inject-menu-ui: --set needs KEY=VALUE, got %r' % item)
        key, value = item.split('=', 1)
        wanted[key.strip()] = value.strip()

    for key, value in wanted.items():
        text = set_key(text, key, value)
    write_toml(args.payload, text)

    # Read back through the FAT: the only proof that the guest will see the keys.
    back = read_toml(args.payload)
    missing = [key for key, value in wanted.items()
               if not re.search(r'^%s\s*=\s*%s\s*$' % (re.escape(key), re.escape(str(value))),
                                back, re.M)]
    if missing:
        raise SystemExit('inject-menu-ui: read-back missing %s' % ', '.join(missing))
    print('inject-menu-ui: %s [ui] %s'
          % (os.path.basename(args.payload),
             ' '.join('%s=%s' % item for item in wanted.items())))


if __name__ == '__main__':
    main()
