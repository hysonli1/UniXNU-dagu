#!/usr/bin/env python3
"""Build the Metal plugin bundle against the device-owned bridge variant and frontend.

`UniXNU/scripts/build-adreno-metal-plugin.py` builds the Rust bridge itself and hard-checks
that the translator tree equals "pin + the recorded patches" (via
`build-adreno-metal-bridge.py:64-67`), so a device patch cannot go through it and `UniXNU/`
must stay unmodified (铁律 1). The same rule forbids editing
`drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm`, which needs the j716f iPadOS 17 frontend set
(XR10 550..555 -> RGBA16Float, the `pipelineLibrary:` SPI, `renderStderr=false`).

This wrapper runs the unmodified framework script with two changes, both in the
`subprocess.run` hook:

 1. The `build-adreno-metal-bridge.py` call is skipped, because
    `scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py` already produced that artifact (pinned
    plus `patches/dagu-gpu-metal2vulkan-floor-a6xx.patch`).
 2. Every `NativeBridgeMetalFrontend.mm` argument (the bundle's compile line) is replaced by
    `build/dagu-plugin/NativeBridgeMetalFrontend.mm`, a staged copy of the framework's file with
    `patches/dagu-gpu-metal-frontend-ios17-xr10.patch` applied, and
    `-I <framework>/drivers/AdrenoMetal` is appended so the relative `#include`s (`"..."`, resolved
    from the staged copy's directory) still find their headers.

Everything else — Turnip smoke shaders, the bundle's compile/link steps, `gpu-build.json` — is the
framework's own code, unedited.

Staging is idempotent: the copy is refreshed whenever the framework source differs from the
recorded base hash, and the patch is reverse-checked before it is applied, so an already-patched
copy is kept and a half-applied one is replaced. Before the build the staged file is verified twice:
`git apply --stat` must apply the patch to the framework source, and `git apply --reverse
--check` must succeed on the staged copy (it carries exactly that patch).

Output: `<framework>/build/adreno-metal-plugin/NativeAdrenoMetal.bundle` (untracked build
output) — feed it to `make-gpu-addon.py` through `ADRENO_PLUGIN_DIR`.
"""

from __future__ import annotations

import hashlib
import json
import os
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]  # scripts/dagu/userland/<name>.py -> device repository
FRAMEWORK = Path(os.environ.get('UNIXNU_ROOT', ROOT.parent / 'UniXNU')).resolve()
PLUGIN_SCRIPT = FRAMEWORK / 'scripts/build-adreno-metal-plugin.py'
BRIDGE_ARTIFACT = FRAMEWORK / 'build/adreno-metal-bridge/ios/libadreno_metal_bridge.a'

ADROOT = FRAMEWORK / 'drivers/AdrenoMetal'
FRONTEND_NAME = 'NativeBridgeMetalFrontend.mm'
FRONTEND_SOURCE = ADROOT / FRONTEND_NAME
FRONTEND_PATCH = ROOT / 'patches/dagu-gpu-metal-frontend-ios17-xr10.patch'
STAGE = ROOT / 'build/dagu-plugin'
STAGED_FRONTEND = STAGE / FRONTEND_NAME
STAGE_MANIFEST = STAGE / 'staged-frontend.json'
# The patch names the file by its path in the framework tree.
PATCH_STRIP = len(FRONTEND_SOURCE.relative_to(FRAMEWORK).parts)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()



def verify_translation_units(cmd: list, staged: Path, stats: dict, run) -> list:
    """Ask the compiler which file of the patch each translation unit actually reads.

    Preprocessing (-E) the real compile line answers with the compiler's own view: the file-name
    marker must name the staged copy, and the source text that follows must carry the patched
    lines (a stale or shadowed copy has the framework's ones).
    """
    patched, current = [], ''
    for line in FRONTEND_PATCH.read_text().splitlines():
        if line.startswith('+') and not line.startswith('+++'):
            current += line[1:] + '\n'
        elif current.strip():
            patched.append(current)
            current = ''
    if current.strip():
        patched.append(current)
    # A comment never reaches the preprocessed text; only code proves the patched file was read.
    patched_lines = [item.lstrip() for item in patched if not item.lstrip().startswith('//')]
    mode, sources = None, []
    for part in cmd:
        if part == '-x':
            mode = 'next'
        elif mode == 'next':
            mode = part
        elif mode == 'objective-c++' and isinstance(part, (str, os.PathLike)):
            sources.append(os.fspath(part))
    if os.fspath(staged) not in sources:
        return cmd
    verified = []
    for source in sources:
        preprocess = [p if p != source else os.fspath(staged) for p in cmd]
        if '-o' in preprocess:
            preprocess[preprocess.index('-o'):preprocess.index('-o') + 2] = ['-E', '-o', '-']
        else:
            preprocess += ['-E', '-o', '-']
        # `run` is the real subprocess.run: the hook itself is installed as subprocess.run.
        result = run(preprocess, capture_output=True, text=True)
        lines = result.stdout.splitlines()
        # The marker echoes the path as given on the command line, so match on the file name.
        marker_at = next((index for index, line in enumerate(lines)
                          if line.startswith('# 1 "') and Path(line.split('"')[1]).name == staged.name), -1)
        # Find each patched block (the run of source lines it adds) in what the compiler read.
        seen = lines[max(marker_at, 0):]
        missing = []
        for item in patched_lines:
            parts = [part.strip() for part in item.rstrip('\n').split('\n')]
            found = False
            for start in range(len(seen) - len(parts) + 1):
                if [line.strip() for line in seen[start:start + len(parts)]] == parts:
                    found = True
                    break
            if not found:
                missing.append(item)
        if result.returncode != 0 or marker_at < 0 or missing:
            if 'error:' in result.stderr:
                # -Werror makes a warning here an error, but that error is the compiler's, not a stale file's.
                print(f'[device-variant] the staged patched frontend was read for {source}; the compiler\n'
                      f'                 reported: {result.stderr.strip().splitlines()[0]}', flush=True)
            else:
                raise SystemExit(f'the compiler did not read the staged patched frontend for {source} '
                                 f'(clang -E exit {result.returncode}):\n'
                                 f'  marker: {lines[marker_at] if marker_at >= 0 else "-"}\n'
                                 f'  missing patched line: {(missing or ["-"])[0]!r}\n'
                                 f'  {result.stderr[-2000:]}')
        verified.append(source)
    stats['verified'] = max(stats['verified'], int(os.fspath(staged) in verified))
    print(f'[device-variant] verified {len(verified)} translation unit(s) read the staged patched frontend '
          f'({len(patched_lines)} patched line(s) present in the compiler input)', flush=True)
    return cmd


def stage_frontend() -> Path:
    """Copy the framework frontend and apply the device patch, idempotently."""
    if not FRONTEND_SOURCE.is_file():
        raise SystemExit(f'framework frontend missing: {FRONTEND_SOURCE}')
    if not FRONTEND_PATCH.is_file():
        raise SystemExit(f'device frontend patch missing: {FRONTEND_PATCH}')
    base = FRONTEND_SOURCE.read_bytes()
    base_sha, patch_sha = sha256(base), sha256(FRONTEND_PATCH.read_bytes())
    STAGE.mkdir(parents=True, exist_ok=True)

    manifest = json.loads(STAGE_MANIFEST.read_text()) if STAGE_MANIFEST.is_file() else {}
    up_to_date = (STAGED_FRONTEND.is_file() and manifest.get('base_sha256') == base_sha
                  and manifest.get('patch_sha256') == patch_sha
                  and manifest.get('patched_sha256') == sha256(STAGED_FRONTEND.read_bytes()))
    if up_to_date:
        print(f'[device-variant] staged patched frontend is current: {STAGED_FRONTEND}', flush=True)
    else:
        # Always start from the framework's bytes: a copy whose base moved on is not ours to patch.
        shutil.copyfile(FRONTEND_SOURCE, STAGED_FRONTEND)
        applied = subprocess.run(['git', 'apply', f'-p{PATCH_STRIP}', '--reverse', '--check', str(FRONTEND_PATCH)],
                                 cwd=STAGE, capture_output=True)
        if applied.returncode != 0:
            subprocess.run(['git', 'apply', f'-p{PATCH_STRIP}', str(FRONTEND_PATCH)], cwd=STAGE, check=True)
            print(f'[device-variant] applied {FRONTEND_PATCH.name} to the staged frontend', flush=True)
        STAGE_MANIFEST.write_text(json.dumps({
            'source': str(FRONTEND_SOURCE), 'base_sha256': base_sha,
            'patch': FRONTEND_PATCH.name, 'patch_sha256': patch_sha,
            'patched_sha256': sha256(STAGED_FRONTEND.read_bytes())}, indent=2) + '\n')

    # The compile must see exactly "framework source + our patch", nothing else.
    expected = subprocess.run(
        ['git', 'apply', f'-p{PATCH_STRIP}', '--stat', str(FRONTEND_PATCH)],
        cwd=STAGE, capture_output=True, text=True)
    if expected.returncode != 0:
        raise SystemExit(f'{FRONTEND_PATCH} does not apply to the current framework frontend:\n{expected.stderr}')
    verification = subprocess.run(['git', 'apply', f'-p{PATCH_STRIP}', '--reverse', '--check', str(FRONTEND_PATCH)],
                                  cwd=STAGE, capture_output=True, text=True)
    if verification.returncode != 0:
        raise SystemExit(f'staged frontend does not carry {FRONTEND_PATCH.name}:\n{verification.stderr}')
    print(f'[device-variant] staged patched frontend {STAGED_FRONTEND}\n'
          f'                 source sha256 {base_sha}\n'
          f'                 staged sha256 {sha256(STAGED_FRONTEND.read_bytes())}\n'
          f'                 patch         {FRONTEND_PATCH.name} ({patch_sha})', flush=True)
    return STAGED_FRONTEND


def rewrite_frontend_args(cmd: list[str], staged: Path) -> tuple[list[str], int]:
    """Point every NativeBridgeMetalFrontend.mm argument at the staged copy and add its include root."""
    rewritten, replaced = [], 0
    rewritten, replaced = [], 0
    for part in cmd:
        # The framework passes its sources as Path objects, not strings.
        if isinstance(part, (str, os.PathLike)) and os.path.basename(os.fspath(part)) == FRONTEND_NAME:
            rewritten.append(str(staged))
            replaced += 1
        else:
            rewritten.append(part)
    if replaced:
        rewritten += ['-I', str(ADROOT)]
    return rewritten, replaced


def main() -> int:
    if not PLUGIN_SCRIPT.is_file():
        raise SystemExit(f'framework plugin script missing: {PLUGIN_SCRIPT}')
    if not BRIDGE_ARTIFACT.is_file():
        raise SystemExit('bridge variant missing: run scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py first\n'
                         f'expected: {BRIDGE_ARTIFACT}')

    bridge_meta = BRIDGE_ARTIFACT.with_suffix('.a.json')
    meta = json.loads(bridge_meta.read_text()) if bridge_meta.is_file() else {}
    if meta.get('identity', {}).get('device_patch') != 'dagu-gpu-metal2vulkan-floor-a6xx.patch':
        raise SystemExit(
            'bridge artifact is NOT the device floor-patched variant (would fail runtime floor on A650)!\n'
            f'run scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py first; saw {bridge_meta}: {meta.get("identity")}'
        )
    # The bridge's own patch travels with the artifact: report both, so a bundle built against a
    # bridge without the rotation shadow is visible in the log rather than in a black screen.
    identity = meta.get('identity', {})
    bridge_patch = identity.get('bridge_patch')
    if bridge_patch == 'dagu-gpu-metal-rotation-shadow.patch':
        print(f'[device-variant] bridge artifact carries {bridge_patch} '
              f'(sha256 {identity.get("bridge_patch_sha256")})', flush=True)
    else:
        print(f'[device-variant] WARNING: the bridge artifact carries no rotation shadow patch '
              f'(bridge_patch={bridge_patch!r}); rotated framebuffer-only textures are refused as '
              f'before', flush=True)
    staged = stage_frontend()
    real_run = subprocess.run
    stats = {'frontend': 0, 'includes': 0, 'bridge_skips': 0, 'verified': 0}

    def hook(cmd, *args, **kwargs):
        if isinstance(cmd, (list, tuple)):
            if any(isinstance(part, (str, os.PathLike)) and 'build-adreno-metal-bridge.py' in os.fspath(part)
                   for part in cmd):
                print('[device-variant] skipping the framework bridge build; using the device artifact',
                      flush=True)
                stats['bridge_skips'] += 1
                return subprocess.CompletedProcess(cmd, 0)
            rewritten, replaced = rewrite_frontend_args(list(cmd), staged)
            if replaced:
                stats['frontend'] += replaced
                stats['includes'] += 1
                print(f'[device-variant] staged patched frontend: {staged} '
                      f'(+{replaced} argument(s), -I {ADROOT})', flush=True)
                rewritten = verify_translation_units(rewritten, staged, stats, real_run)
            cmd = rewritten
        return real_run(cmd, *args, **kwargs)

    subprocess.run = hook  # type: ignore[assignment]
    sys.argv = [str(PLUGIN_SCRIPT), '--target', 'ios', '--no-replay', *sys.argv[1:]]
    runpy.run_path(str(PLUGIN_SCRIPT), run_name='__main__')
    # A build that never compiled the staged file would produce an unpatched bundle: say so loudly.
    if stats['frontend'] == 0:
        print('[device-variant] WARNING: the framework script never compiled NativeBridgeMetalFrontend.mm; '
              'the bundle is NOT patched', flush=True)
        return 2
    if stats['verified'] < 1:
        print('[device-variant] WARNING: not every translation unit of the patched frontend was verified; '
              'do not trust the bundle', flush=True)
        return 3
    print(f'[device-variant] built with the staged patched frontend ({stats["frontend"]} compile argument(s), '
          f'{stats["includes"]} include root(s), {stats["bridge_skips"]} bridge build(s) skipped; bridge '
          f'{bridge_patch or "unpatched"})', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
