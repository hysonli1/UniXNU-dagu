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

The bridge's own Rust sources are staged the same way: `drivers/AdrenoMetal/bridge/` is copied to
`build/dagu-bridge/bridge-src/`, `patches/dagu-gpu-metal-rotation-shadow.patch` is applied to that
copy (idempotently: reverse-checked first), and `Cargo.toml`'s `[lib] path` points at the copy's
`NativeMetalBridge.rs`. The patch adds `NativeMetalRotation.rs` and the hooks that give a rotated
`framebufferOnly` IOSurface texture a logical shadow (`setRotation:`). `--no-rotation-patch` stages
and builds the untouched bridge, which is the baseline the patched build is compared against.

The patch's fifth AIR fixture, `package/drivers/Adreno650/shaders/rotate_convert.ll`, is assembled
here like the framework's own shaders and exported as `NMB_ROTATE_AIR`; `NativeMetalRotation.rs`
`include_bytes!`s it, so the bridge carries the kernels without the framework's shaders directory
(the device repository owns the file).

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
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]  # scripts/dagu/userland/<name>.py -> device repository
FRAMEWORK = Path(os.environ.get('UNIXNU_ROOT', ROOT.parent / 'UniXNU')).resolve()
TRANSLATOR = FRAMEWORK / '.cache/gpu-reference/metal2vulkan'
BRIDGE_PATCH = ROOT / 'patches/dagu-gpu-metal-rotation-shadow.patch'
ROTATE_SHADER = ROOT / 'package/drivers/Adreno650/shaders/rotate_convert.ll'
PATCH = ROOT / 'patches/dagu-gpu-metal2vulkan-floor-a6xx.patch'
M1_PATCH = ROOT / 'patches/dagu-gpu-metal-rotation-m1.patch'
STAGE = ROOT / 'build/dagu-bridge/src'
BRIDGE = FRAMEWORK / 'drivers/AdrenoMetal/bridge'
BRIDGE_STAGE = ROOT / 'build/dagu-bridge/bridge-src'


def run(cmd, **kwargs):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run(cmd, check=True, **kwargs)


def patch_env(where: Path) -> dict:
    """The environment a staged-tree `git apply` runs under: as if no repository were above it.

    The device repository ignores `build/`, and `git apply` inside a work tree silently SKIPS a
    patch whose paths are ignored -- printing "Skipped patch" and returning success -- which would
    leave a freshly staged copy unpatched and a `--reverse --check` answering "already applied"
    for a tree that never was. Pointing `GIT_DIR` at a path that is not a repository makes the
    call a plain patch application over the files, which is what staging is.
    """
    env = dict(os.environ)
    env.pop('GIT_WORK_TREE', None)
    env['GIT_DIR'] = str(Path(tempfile.gettempdir()) / 'dagu-staging-not-a-repository')
    return env


def git_apply(args: list, where: Path) -> int:
    return subprocess.run(['git', 'apply', *args], cwd=where, env=patch_env(where),
                          capture_output=True).returncode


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
    applied = git_apply(['--reverse', '--check', str(PATCH)], STAGE) == 0
    if not applied:
        status = git_apply([str(PATCH)], STAGE)
        if status != 0:
            raise SystemExit(f'{PATCH.name} does not apply to the staged translator: {STAGE}')
        print('applied', PATCH.name)
    # The M1 rotation-lowering compiler patch goes over the floor patch, idempotently.
    if not M1_PATCH.is_file():
        raise SystemExit(f'M1 compiler patch missing: {M1_PATCH}')
    if apply_patch(M1_PATCH, STAGE):
        print('applied', M1_PATCH.name)


def apply_patch(patch: Path, where: Path) -> bool:
    """Apply `patch` to `where` unless it is already applied, and answer whether it did.

    `git apply --reverse --check` succeeds only on a tree that already carries the patch, which is
    what makes staging idempotent: a copy staged by an earlier run, or a half-applied one, is not
    patched twice.
    """
    if git_apply(['--reverse', '--check', str(patch)], where) == 0:
        return False
    run(['git', 'apply', str(patch)], cwd=where, env=patch_env(where))
    return True


def stage_bridge(force: bool, rotation_patch: bool) -> Path:
    """Copy the framework bridge, and put the rotation shadow patch on (or take it off) the copy."""
    if force and BRIDGE_STAGE.is_dir():
        shutil.rmtree(BRIDGE_STAGE)
    if not (BRIDGE_STAGE / 'NativeMetalBridge.rs').is_file():
        if not BRIDGE.is_dir():
            raise SystemExit(f'bridge source missing: {BRIDGE} (is the submodule initialized?)')
        print(f'staging {BRIDGE} -> {BRIDGE_STAGE}')
        BRIDGE_STAGE.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(BRIDGE, BRIDGE_STAGE, symlinks=True)
    if rotation_patch:
        if not BRIDGE_PATCH.is_file():
            raise SystemExit(f'device bridge patch missing: {BRIDGE_PATCH}')
        try:
            if apply_patch(BRIDGE_PATCH, BRIDGE_STAGE):
                print('applied', BRIDGE_PATCH.name)
        except subprocess.CalledProcessError:
            # The copy is not this patch's base (the framework's bridge moved on): start again from
            # the framework's bytes rather than patching a stale tree.
            print(f'{BRIDGE_PATCH.name} does not apply to the staged bridge; re-staging it')
            shutil.rmtree(BRIDGE_STAGE)
            shutil.copytree(BRIDGE, BRIDGE_STAGE, symlinks=True)
            run(['git', 'apply', str(BRIDGE_PATCH)], cwd=BRIDGE_STAGE, env=patch_env(BRIDGE_STAGE))
    else:
        # The baseline: the framework's bridge exactly, without the rotation shadow. A copy that
        # already carries it is taken back to the framework's bytes.
        if BRIDGE_PATCH.is_file() and git_apply(['--reverse', '--check', str(BRIDGE_PATCH)], BRIDGE_STAGE) == 0:
            run(['git', 'apply', '--reverse', str(BRIDGE_PATCH)], cwd=BRIDGE_STAGE, env=patch_env(BRIDGE_STAGE))
            print('reversed', BRIDGE_PATCH.name, '(baseline build, no rotated textures)')
    if not (BRIDGE_STAGE / 'NativeMetalBridge.rs').is_file():
        raise SystemExit(f'staged bridge is incomplete: {BRIDGE_STAGE}')
    return BRIDGE_STAGE / 'NativeMetalBridge.rs'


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
    ap.add_argument('--force-stage', action='store_true', help='re-copy the translator and the bridge first')
    ap.add_argument('--keep-staged', action='store_true', help='do not refresh the Cargo.toml')
    ap.add_argument('--no-rotation-patch', action='store_true',
                    help='build the bridge without patches/dagu-gpu-metal-rotation-shadow.patch '
                         '(the bit-for-bit baseline the patched build is compared against)')
    args = ap.parse_args()

    stage_source(args.force_stage)
    bridge_rs = stage_bridge(args.force_stage, not args.no_rotation_patch)

    triple = {'ios': 'aarch64-apple-ios', 'ios27': 'arm64e-apple-ios',
              'macos27': 'arm64e-apple-darwin', 'host': 'aarch64-apple-darwin'}[args.target]
    arm64e = args.target in ('ios27', 'macos27')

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
    rotate_air = fixtures / 'rotate_convert.air'
    adr = FRAMEWORK / 'drivers/AdrenoMetal'
    assemble_fixture(llvm_as, STAGE / 'crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll', air)
    assemble_fixture(llvm_as, STAGE / 'crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll', fc_air)
    assemble_fixture(llvm_as, adr / 'shaders/scanout_convert.ll', scanout_air)
    assemble_fixture(llvm_as, adr / 'shaders/ycbcr_convert.ll', ycbcr_air)
    # The device repository's own shader: the rotated-plane kernels NativeMetalRotation.rs reads.
    assemble_fixture(llvm_as, ROTATE_SHADER, rotate_air)

    env = dict(os.environ)
    env.update(NMB_COMPONENT_ID=os.environ.get('NMB_COMPONENT_ID', 'device'),
               NMB_RUNTIME_ID=os.environ.get('NMB_RUNTIME_ID', 'device'),
               NMB_FIXTURE_AIR=str(air), NMB_FC_AIR=str(fc_air),
               NMB_SCANOUT_AIR=str(scanout_air), NMB_YCBCR_AIR=str(ycbcr_air),
               NMB_ROTATE_AIR=str(rotate_air),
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
    m1_digest = hashlib.sha256(M1_PATCH.read_bytes()).hexdigest()[:32]
    # The bridge's own patch travels with the artifact too: the plugin script checks both, so an
    # artifact cannot be mistaken for one built from the framework's bridge.
    bridge_patch_digest = hashlib.sha256(BRIDGE_PATCH.read_bytes()).hexdigest()[:32] if BRIDGE_PATCH.is_file() else ''
    applied = BRIDGE_PATCH.is_file() and git_apply(['--reverse', '--check', str(BRIDGE_PATCH)], BRIDGE_STAGE) == 0
    runtime = hashlib.sha256((component + '\n' + patch_digest + '\n' + m1_digest + '\n' + bridge_patch_digest).encode()).hexdigest()[:32]
    record = {'identity': {'target': args.target, 'component': component, 'runtime': runtime,
                           'device_patch': PATCH.name, 'device_patch_sha256': patch_digest,
                           'm1_patch': M1_PATCH.name, 'm1_patch_sha256': m1_digest,
                           'bridge_patch': BRIDGE_PATCH.name if applied else '',
                           'bridge_patch_sha256': bridge_patch_digest if applied else ''},
              'artifact_sha256': hashlib.sha256(final.read_bytes()).hexdigest()}
    final.with_suffix('.a.json').write_text(json.dumps(record, indent=2) + '\n')
    print(f'\nbuilt {final} ({final.stat().st_size} bytes)')
    print(f'identity: {json.dumps(record["identity"])}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
