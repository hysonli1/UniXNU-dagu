#!/usr/bin/env python3
"""dagu Data-seed preference step: run the official skip-setup tool, then add one key.

Why a wrapper instead of a new tool: the official `scripts/seed-data-skip-setup.py` owns the
whole preference policy for this OS (UniXNU/docs/guide/skip-setup.md:40-49 lists every file it
merges), and it has no option for extra keys. Re-implementing that policy in the device
repository would fork it. So this runs the official tool into an intermediate seed and then
adds exactly one preference to the result.

The one key, and where it comes from:

    e5.toml:448  "Use backboardd CAEnableDeepFramebuffer=false for this SDR panel"

    refs/UniXNU-sheng/scripts/make-nosetup-seed27.py:34-42 shows the shape -- the value goes
    into Library/Preferences/backboardd.plist as a plist boolean False.

Nothing else is added. One variable per round.

Invoked by the payload step through the board file exactly like the official tool:

    [payload] skip_setup_tool = "scripts/dagu/seed-data-dagu-prefs.py"
              skip_setup_args = ["--no-auto-dim"]

The payload passes BASE OUTPUT followed by skip_setup_args (UniXNU/docs/guide/skip-setup.md:44-46),
and keeps the original seed unchanged.
"""
import json
import os
import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'drivers/DarwinBoot/Test'))
import packed_ramdisk  # noqa: E402  (the official tool imports it the same way)

OFFICIAL = Path(__file__).resolve().parents[1] / 'seed-data-skip-setup.py'
# 必须写进 com.apple.backboardd（CFPreferencesCurrentApplication 读的 domain），
# 写成 'backboardd' 会落进 backboardd.plist 导致 QuartzCore 读不到，继续走
# 'b3a8'（RGB10A8_2P_XR10）并在 metal2vulkan luma_boost_lph 触发 COREANIMATION SIGABRT（fl37 .ips 实证）。
# 见 amethyst-bluedmc-amethyst.md:375、e5.md:433。
EXTRA_FILE = 'com.apple.backboardd'
EXTRA_VALUES = {
    'CAEnableDeepFramebuffer': False,
    'CAEnableFramebufferCompression': False,
    'CAEnableIOSurfaceCompression': False,
}


def merge_pref(var, name, values):
    """Same shape as the official merge_pref (seed-data-skip-setup.py:32-39)."""
    path = var / 'mobile/Library/Preferences' / (name + '.plist')
    path.parent.mkdir(parents=True, exist_ok=True)
    data = plistlib.loads(path.read_bytes()) if path.exists() else {}
    data.update(values)
    path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY))
    os.chmod(path, 0o600)
    print('pref', name, sorted(values))


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    base, output = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    passthrough = sys.argv[3:]
    if output.exists():
        sys.exit('Refuse to overwrite ' + str(output))
    if not OFFICIAL.is_file():
        sys.exit('the official skip-setup tool is missing: ' + str(OFFICIAL))

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='dagu-prefs-', dir=output.parent) as td:
        staged = Path(td) / 'official.dbr'
        command = [sys.executable, str(OFFICIAL), str(base), str(staged)] + passthrough
        print('running', ' '.join(command))
        result = subprocess.run(command)
        if result.returncode != 0 or not staged.is_file():
            sys.exit('the official skip-setup tool failed; the seed is unchanged')

        raw = Path(td) / 'seed.raw'
        blob = staged.read_bytes()
        logical, extents = packed_ramdisk.regions(blob)
        with raw.open('wb') as handle:
            handle.truncate(logical)
            for offset, data in extents:
                handle.seek(offset)
                handle.write(data)
        mount = Path(td) / 'mount'
        mount.mkdir()
        attached = plistlib.loads(subprocess.check_output(
            ['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse',
             '-owners', 'off', '-mountpoint', str(mount), '-plist', str(raw)]))
        device = attached['system-entities'][0]['dev-entry']
        try:
            if not (mount / 'mobile').is_dir():
                sys.exit('the edited seed has no /mobile; wrong base image?')
            merge_pref(mount, EXTRA_FILE, EXTRA_VALUES)
        finally:
            subprocess.run(['hdiutil', 'detach', device], check=True)
        if raw.read_bytes()[32:36] != b'NXSB':
            sys.exit('the edited image is no APFS container any more')
        metadata = packed_ramdisk.pack(raw, output)

    report = dict(base_sha256=packed_ramdisk.inspect(base)[0]['sha256'], output=metadata,
                  extra_preferences={EXTRA_FILE: sorted(EXTRA_VALUES)},
                  no_auto_dim='--no-auto-dim' in passthrough,
                  source='UniXNU-dagu/scripts/dagu/seed-data-dagu-prefs.py',
                  authority='e5.toml:448; refs/UniXNU-sheng/scripts/make-nosetup-seed27.py:34-42')
    output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
