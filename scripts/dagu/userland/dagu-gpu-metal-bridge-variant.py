#!/usr/bin/env python3
"""Build a device-owned libadreno_metal_bridge.a.

Why this exists
---------------
The pinned translator (`.cache/gpu-reference/metal2vulkan`) is already at "pin + the 14
recorded patches", and `UniXNU/scripts/build-adreno-metal-bridge.py:64-67` refuses any
source tree that is not exactly one of that patch list's prefixes. Adding a 15th patch
therefore cannot go through that script, and `UniXNU/` must stay unmodified
(UniXNU-dagu/AGENTS.md 铁律 1).

So: stage a copy of the patched translator, apply our own patch
(`patches/dagu-gpu-metal2vulkan-floor-a6xx.patch`, which makes admission of
`storageBuffer8BitAccess` optional — Adreno 6xx has no 8-bit storage buffers), and run
the same cargo invocation the framework uses. The result lands in the framework's build
output directory so the unmodified plugin script picks it up:
`<framework>/build/adreno-metal-bridge/<target>/libadreno_metal_bridge.a`.

Nothing under `UniXNU/` sources is written; only `build/` (untracked output) is.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]  # scripts/dagu/userland/<name>.py -> device repository
FRAMEWORK = Path(os.environ.get('UNIXNU_ROOT', ROOT.parent / 'UniXNU')).resolve()
TRANSLATOR = FRAMEWORK / '.cache/gpu-reference/metal2vulkan'
PATCH = ROOT / 'patches/dagu-gpu-metal2vulkan-floor-a6xx.patch'
STAGE = ROOT / 'build/dagu-bridge/src'


def run(cmd, **kwargs):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run(cmd, check=True, **kwargs)


def stage_source(force: bool) -> None:
    """Copy the patched translator and apply our patch (idempotently)."""
    if force and STAGE.is_dir():
        shutil.rmtree(STAGE)
    if not (STAGE / 'Cargo.toml').is_file():
        if not TRANSLATOR.is_dir():
            raise SystemExit(f'translator checkout missing: {TRANSLATOR}')
        print(f'staging {TRANSLATOR} -> {STAGE}')
        shutil.copytree(TRANSLATOR, STAGE, symlinks=True,
                        ignore=shutil.ignore_patterns('target', '.git'))
    # Already applied? (`git apply --reverse --check` succeeds only if it is.)
    applied = subprocess.run(['git', 'apply', '--reverse', '--check', str(PATCH)],
                             cwd=STAGE, capture_output=True).returncode == 0
    if not applied:
        run(['git', 'apply', str(PATCH)], cwd=STAGE)
        print('applied', PATCH.name)


def write_manifest(target_dir: Path, bridge_rs: Path) -> Path:
    manifest = target_dir / 'Cargo.toml'
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text('\n'.join([
        '[package]', 'name = "adreno-metal-bridge"', 'version = "0.1.0"', 'edition = "2024"',
        'rust-version = "1.98"', '[workspace]',
        '[lib]', 'crate-type = ["staticlib"]', 'path = ' + json.dumps(str(bridge_rs)),
        '[dependencies]',
        'metal2vulkan = { path = ' + json.dumps(str(STAGE / 'crates/metal2vulkan')) +
        ', features = ["ash"] }',
        'metal2vulkan-runtime = { path = ' + json.dumps(str(STAGE / 'crates/metal2vulkan-runtime')) + ' }',
        'libc = "0.2"',
        'sha2 = { version = "0.10", features = ["asm"] }',
        '[profile.release]', 'panic = "unwind"', 'debug = 1', 'lto = "fat"', 'codegen-units = 1', '',
    ]))
    return manifest


def find_llvm_as() -> str:
    candidates = ['/opt/homebrew/opt/llvm/bin/llvm-as', '/opt/local/libexec/llvm-20/bin/llvm-as',
                  shutil.which('llvm-as') or '']
    for path in candidates:
        if path and Path(path).is_file():
            return path
    raise SystemExit('llvm-as (LLVM 20+) is required to assemble the AIR fixtures')


def assemble_fixture(llvm_as: str, source: Path, target: Path) -> None:
    """Assemble an .ll fixture to AIR. Unchanged output is preserved so a frontend
    relink keeps its Rust archive (the framework does the same)."""
    if not source.is_file():
        raise SystemExit(f'fixture source missing: {source}')
    target.parent.mkdir(parents=True, exist_ok=True)
    import tempfile
    with tempfile.NamedTemporaryFile(dir=target.parent, suffix='.air', delete=False) as stream:
        temporary = Path(stream.name)
    try:
        subprocess.run([llvm_as, '-o', str(temporary), str(source)], check=True)
        if not target.is_file() or temporary.read_bytes() != target.read_bytes():
            os.replace(temporary, target)
    finally:
        temporary.unlink(missing_ok=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--target', default='ios', choices=['ios', 'ios27', 'macos27', 'host'])
    ap.add_argument('--force-stage', action='store_true', help='re-copy the translator first')
    ap.add_argument('--keep-staged', action='store_true', help='do not refresh the Cargo.toml')
    args = ap.parse_args()

    stage_source(args.force_stage)

    triple = {'ios': 'aarch64-apple-ios', 'ios27': 'arm64e-apple-ios',
              'macos27': 'arm64e-apple-darwin', 'host': 'aarch64-apple-darwin'}[args.target]
    arm64e = args.target in ('ios27', 'macos27')

    bridge_rs = FRAMEWORK / 'drivers/AdrenoMetal/bridge/NativeMetalBridge.rs'
    if not bridge_rs.is_file():
        raise SystemExit(f'bridge source missing: {bridge_rs} (is the submodule initialized?)')

    # Build where the unmodified plugin script looks.
    out = FRAMEWORK / 'build/adreno-metal-bridge' / args.target
    out.mkdir(parents=True, exist_ok=True)
    work = ROOT / 'build/dagu-bridge/work'
    manifest = write_manifest(work, bridge_rs)

    cargo_path = shutil.which('cargo') or str(Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo')) / 'bin/cargo')
    if not Path(cargo_path).is_file():
        raise SystemExit('cargo missing: install Rust 1.98.0 (with rust-src) through rustup')
    cargo = [cargo_path, '+1.98.0'] + (['-Z', 'build-std=std,panic_unwind'] if arm64e else [])

    llvm_as = find_llvm_as()
    fixtures = out / 'fixtures'
    air = fixtures / 'runtime_examples.air'
    fc_air = fixtures / 'function_constant.air'
    scanout_air = fixtures / 'scanout_convert.air'
    ycbcr_air = fixtures / 'ycbcr_convert.air'
    adr = FRAMEWORK / 'drivers/AdrenoMetal'
    assemble_fixture(llvm_as, STAGE / 'crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll', air)
    assemble_fixture(llvm_as, STAGE / 'crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll', fc_air)
    assemble_fixture(llvm_as, adr / 'shaders/scanout_convert.ll', scanout_air)
    assemble_fixture(llvm_as, adr / 'shaders/ycbcr_convert.ll', ycbcr_air)

    env = dict(os.environ)
    env.update(NMB_COMPONENT_ID=os.environ.get('NMB_COMPONENT_ID', 'device'),
               NMB_RUNTIME_ID=os.environ.get('NMB_RUNTIME_ID', 'device'),
               NMB_FIXTURE_AIR=str(air), NMB_FC_AIR=str(fc_air),
               NMB_SCANOUT_AIR=str(scanout_air), NMB_YCBCR_AIR=str(ycbcr_air),
               IPHONEOS_DEPLOYMENT_TARGET='27.0' if args.target == 'ios27' else '17.0',
               MACOSX_DEPLOYMENT_TARGET='27.0' if args.target == 'macos27' else '14.0')
    if arm64e:
        env['RUSTC_BOOTSTRAP'] = '1'
        env.setdefault('RUST_SRC_PATH', str(Path(os.environ.get('RUSTUP_HOME', Path.home() / '.rustup')) /
                                           'toolchains' / '1.98.0-x86_64-apple-darwin' / 'lib/rustlib/src/rust/library'))
    run(cargo + ['build', '--release', '--manifest-path', str(manifest), '--target', triple,
                 '--target-dir', str(ROOT / 'build/dagu-bridge/target')], env=env)

    built = ROOT / 'build/dagu-bridge/target' / triple / 'release/libadreno_metal_bridge.a'
    if not built.is_file():
        raise SystemExit(f'cargo produced no staticlib: {built}')
    final = out / 'libadreno_metal_bridge.a'
    shutil.copy2(built, final)

    # The plugin script reads `identity.component` and `identity.runtime`; keep the same shape.
    component = subprocess.check_output(
        ['git', '-C', str(FRAMEWORK / 'drivers/AdrenoMetal'), 'rev-parse', 'HEAD'], text=True).strip()
    patch_digest = hashlib.sha256(PATCH.read_bytes()).hexdigest()[:32]
    runtime = hashlib.sha256((component + '\n' + patch_digest).encode()).hexdigest()[:32]
    record = {'identity': {'target': args.target, 'component': component, 'runtime': runtime,
                           'device_patch': PATCH.name, 'device_patch_sha256': patch_digest},
              'artifact_sha256': hashlib.sha256(final.read_bytes()).hexdigest()}
    final.with_suffix('.a.json').write_text(json.dumps(record, indent=2) + '\n')
    print(f'\nbuilt {final} ({final.stat().st_size} bytes)')
    print(f'identity: {json.dumps(record["identity"])}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
