#!/usr/bin/env python3
"""compose-hooks.py —— SysHook 构建期**单趟**编排器（Phase 2）。

把一个 OS profile 的全部用户态 Hook 单元（package/core/SysHook/hooks/<os-profile>/*.toml）一次性
编排成三个交付件，彻底消灭 v108 之前那种「每个服务一个 dagu-*-userland.py，各自套娃读上一个
addon、各自重签 launchd.plist」的串行链：

    build/hooks/<profile>-addon.bin    NGPUADD2：所有单元的文件 + xpc/launchd.plist(.sig)
                                       + 第 29 条 hooks.manifest
    build/hooks/hooks-trust.json       owner trust 清单（11 条 cdhash + constraintCategory）
    build/hooks/hooks-build.env        GPU_ADDON / HOOKS_TRUST_MANIFEST / OWNER_TRUST_BUNDLE
                                       绝对路径，`HOOKS_ENV=... bash build-boot.sh` 一步消费

确定性来自「单次合并」：launchd 缓存只从只读 stock 起步、按 (priority, unit_id) 施加全部 delta、
序列化一次、签名一次，因此每单元声明的 priority 就是 CDHash 的输入之一，不再有
`superseded_cdhash` 这种中间态。

零第三方依赖：tomllib / plistlib / zlib / struct / hashlib / json / subprocess，全部 Python 3.12
标准库。唯一的外部程序是 `codesign`（只用来读 Mach-O 里**已经存在**的签名，绝不在构建期重签
任何人的二进制）。

用法：
    python3 scripts/dagu/compose-hooks.py                    # 生成三个交付件
    python3 scripts/dagu/compose-hooks.py --check            # 只校验磁盘产物是否与声明同步
    python3 scripts/dagu/compose-hooks.py --self-test        # 自测全部护栏（写临时目录）
    python3 scripts/dagu/compose-hooks.py --verify-golden build/dagu-plugin/…-addon.bin
"""
from __future__ import annotations

import argparse
import hashlib
import json
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
NGPU_ROOT = "/private/var/ngpu"
MANIFEST_MAGIC = "# SYSHOOK-MANIFEST v1"
MANIFEST_HEADER = (
    MANIFEST_MAGIC + "\n"
    "# 字段(TAB分隔): name\tboot_arg\tsrc\ttarget\tkeeper\tprobe\n"
    '# boot_arg 为 "-" 表示无 boot_arg 门控（只要在清单内且源目录存在即挂）\n'
)
INT32_MAX = 0x7FFFFFFF
ADDON_MAX_ENTRIES = 4096
ADDON_MAX_PLEN = 160
NAME_RE = re.compile(r'^[a-z0-9._-]{1,31}$')
BOOT_ARG_RE = re.compile(r'^[A-Za-z0-9._-]{1,31}$')
HEX40 = re.compile(r'^[0-9a-f]{40}$')
DEFAULT_OUT_DIR = 'build/hooks'
DEFAULT_GOLDEN_TRUST = '{unixnu}/build/adreno-metal-plugin/owner-trust.bundle'

# --verify-golden 钉住的设备实测值（v108 的 dagu-gpu-audio-lockdown-bt-wifi-diag-addon.bin）。
# 前两项是合并后 launchd 缓存与其 4 KiB 签名的 sha256，末项是同一个 CodeDirectory 的 CDHash；
# sig 的完整 sha256 只在这里按 16 hex 比对（它与 plist 一一对应，plist 已经全串钉死了）。
GOLDEN_PLIST_SHA256 = '854cc9fc3a9ea1293ba9bd301a4c0081acdbf82dade5120a0728e8880442ccef'
GOLDEN_SIG_SHA256_PREFIX = 'd85de8d0e326c9bc'
GOLDEN_CDHASH = '10658e4d3a336e407e0f68093207025d19c7e3cf'

MH_MAGIC_64 = 0xFEEDFACF
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CS_SLOT_CODE_DIRECTORY = 0


def die(message):
    raise SystemExit('compose-hooks: ' + message)


def rel(path):
    try:
        return str(Path(path).resolve().relative_to(REPO))
    except ValueError:
        return str(path)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def pad8(data):
    return data + bytes(-len(data) % 8)


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, **kwargs)
    if result.returncode:
        die('command failed (%d): %s\n%s%s'
            % (result.returncode, ' '.join(str(p) for p in command),
               result.stdout or '', result.stderr or ''))
    return result


# --------------------------------------------------------------------------------------------------
# NGPUADD2（见 UniXNU/scripts/make-gpu-addon.py 与 UniXNU/scripts/addon-add-dir.py）。
# 条目 = (name, mode, body)；header 24 B，条目 24 B + 8 对齐的 name + 8 对齐的 zlib 流。
# --------------------------------------------------------------------------------------------------
def parse_addon(data):
    if data[:8] != b'NGPUADD2':
        die('not a NGPUADD2 addon (magic %r)' % data[:8])
    count = struct.unpack_from('<I', data, 8)[0]
    at, files = 24, []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        at += 24
        name = data[at:at + plen - 1].decode()
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            die('%s declares %d bytes, decompressed %d' % (name, size, len(body)))
        at += (packed + 7) & ~7
        files.append((name, mode, body))
    return files


def read_addon(path):
    try:
        return parse_addon(Path(path).read_bytes())
    except OSError as error:
        die('cannot read %s: %s' % (rel(path), error))


def write_addon(entries):
    out = bytearray()
    for entry in entries:
        raw = entry['name'].encode() + b'\0'
        packed = zlib.compress(entry['body'], 9)
        out += struct.pack('<IIQQ', len(raw), entry['mode'], len(entry['body']), len(packed))
        out += pad8(raw) + pad8(packed)
    return b'NGPUADD2' + struct.pack('<IIQ', len(entries), 0, 24 + len(out)) + bytes(out)


def validate_addon(blob, entries):
    """四道内核校验（一次都不能少，否则失败点会推迟到 mcopy 甚至设备侧）。"""
    count = len(entries)
    if not 1 <= count <= ADDON_MAX_ENTRIES:
        die('addon entry count %d is outside 1..%d' % (count, ADDON_MAX_ENTRIES))
    seen = set()
    for entry in entries:
        name, mode, body = entry['name'], entry['mode'], entry['body']
        if not name:
            die('addon entry with an empty name')
        if name.startswith('/'):
            die('addon entry %r has a leading /; every addon path is relative to /private/var/ngpu'
                % name)
        if '..' in name:
            die('addon entry %r contains ".."' % name)
        if '\0' in name:
            die('addon entry %r contains NUL' % name)
        plen = len(name.encode()) + 1
        if not 2 <= plen <= ADDON_MAX_PLEN:
            die('addon entry %r packs %d name bytes, outside 2..%d'
                % (name, plen, ADDON_MAX_PLEN))
        if mode & ~0o777:
            die('addon entry %r has mode %#o with bits outside 0777' % (name, mode))
        if not 0 < len(body) <= INT32_MAX:
            die('addon entry %r carries %d bytes (want 1..INT32_MAX)' % (name, len(body)))
        packed = len(zlib.compress(body, 9))
        if not 0 < packed <= INT32_MAX:
            die('addon entry %r packs to %d bytes (want 1..INT32_MAX)' % (name, packed))
        if name in seen:
            die('duplicate addon entry %r' % name)
        seen.add(name)
    if len(blob) < 24:
        die('addon blob is %d bytes' % len(blob))
    declared = struct.unpack_from('<Q', blob, 16)[0]
    if declared != len(blob):
        die('addon header declares total=%d but the blob is %d bytes' % (declared, len(blob)))


# --------------------------------------------------------------------------------------------------
# launchd 缓存的 detached CodeDirectory（规范逐字复用 scripts/dagu/userland/dagu-wifi-userland.py:308-343）。
# --------------------------------------------------------------------------------------------------
def build_detached_codesig(data, ident, *, version, flags, page_shift=12, runtime=0):
    req_blob = struct.pack('>III', 0xFADE0C01, 12, 0)
    req_hash = hashlib.sha256(req_blob).digest()
    cms_blob = struct.pack('>II', 0xFADE0B01, 8)

    page_size = 1 << page_shift
    n_code = (len(data) + page_size - 1) // page_size
    n_spec = 2
    ident_bytes = ident.encode('utf-8') + b'\0'
    hdr_size = 96 if version >= 0x20500 else 88
    ident_off = hdr_size
    hash_off = ident_off + len(ident_bytes) + n_spec * 32
    code_hashes = b''.join(hashlib.sha256(data[i * page_size:(i + 1) * page_size]).digest()
                           for i in range(n_code))
    special_hashes = req_hash + b'\x00' * 32
    cd_len = hash_off + len(code_hashes)
    header = struct.pack('>IIIIIIIIIBBBBIIIIQQQQ',
                         0xFADE0C02, cd_len, version, flags, hash_off, ident_off, n_spec, n_code,
                         len(data) & 0xFFFFFFFF, 32, 2, 0, page_shift, 0, 0, 0, 0, 0, 0, 0, 0)
    if version >= 0x20500:
        header += struct.pack('>II', runtime, 0)
    assert len(header) == hdr_size
    cd = header + ident_bytes + special_hashes + code_hashes
    assert len(cd) == cd_len
    cdhash = hashlib.sha256(cd).hexdigest()[:40]

    blobs = [(0x0, cd), (0x2, req_blob), (0x10000, cms_blob)]
    offset = 12 + 8 * len(blobs)
    index, body = bytearray(), bytearray()
    for slot, blob in blobs:
        index += struct.pack('>II', slot, offset)
        body += blob
        offset += len(blob)
    superblob = struct.pack('>III', 0xFADE0CC0, offset, len(blobs)) + bytes(index) + bytes(body)
    return superblob, cdhash


def check_stock_cdhash(stock, cache):
    """前置自证：磁盘上的 stock plist 必须就是 profile 钉的那一版（按字节重算，不信文件名）。"""
    digest = sha256(stock)
    if digest != cache['stock_sha256']:
        die('stock launchd.plist sha256 is %s, profile pins %s' % (digest, cache['stock_sha256']))
    _sig, cdhash = build_detached_codesig(stock, cache['stock_ident'],
                                          version=cache['stock_version'],
                                          flags=cache['stock_flags'],
                                          page_shift=cache.get('page_shift', 12),
                                          runtime=cache['stock_runtime'])
    if cdhash != cache['stock_cdhash']:
        die('stock launchd CacheDirectory is %s, profile pins %s: this merge targets another image'
            % (cdhash, cache['stock_cdhash']))
    return cdhash


# --------------------------------------------------------------------------------------------------
# Mach-O CDHash：codesign 读一遍 + 内嵌 CodeDirectory 自己算一遍，两者必须一致。
# --------------------------------------------------------------------------------------------------
def embedded_cdhash(path):
    data = Path(path).read_bytes()
    if len(data) < 32 or struct.unpack_from('<I', data, 0)[0] != MH_MAGIC_64:
        die('%s is not a thin 64-bit Mach-O' % rel(path))
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at, link = 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == LC_CODE_SIGNATURE:
            link = struct.unpack_from('<II', data, at + 8)
        at += size
    if link is None:
        die('%s carries no LC_CODE_SIGNATURE' % rel(path))
    dataoff, datasize = link
    if dataoff + datasize > len(data) or datasize < 12:
        die('%s: LC_CODE_SIGNATURE runs past the file' % rel(path))
    magic, length, count = struct.unpack_from('>III', data, dataoff)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or not 12 <= length <= datasize:
        die('%s: malformed code signature superblob' % rel(path))
    superblob = data[dataoff:dataoff + length]
    for index in range(count):
        kind, offset = struct.unpack_from('>II', superblob, 12 + 8 * index)
        if kind != CS_SLOT_CODE_DIRECTORY:
            continue
        size = struct.unpack_from('>I', superblob, offset + 4)[0]
        cd = superblob[offset:offset + size]
        if struct.unpack_from('>I', cd, 0)[0] != CSMAGIC_CODEDIRECTORY:
            die('%s: unexpected CodeDirectory magic' % rel(path))
        return hashlib.sha256(cd).hexdigest()[:40]
    die('%s: no CodeDirectory in the signature' % rel(path))


def codesign_cdhash(path):
    result = subprocess.run(['codesign', '--display', '--verbose=4', str(path)],
                            capture_output=True, text=True)
    if result.returncode:
        die('%s: codesign --display failed\n%s' % (rel(path), result.stderr))
    match = re.search(r'^CDHash=([0-9a-f]{40})$', result.stderr, re.M)
    if not match:
        die('%s: codesign printed no CDHash' % rel(path))
    embedded = embedded_cdhash(path)
    if match.group(1) != embedded:
        die('%s: codesign CDHash %s != the CodeDirectory hash %s'
            % (rel(path), match.group(1), embedded))
    return embedded


# --------------------------------------------------------------------------------------------------
# hooks.manifest（SysHookManifest.h 的格式与白名单校验；坏一行就当配置错误直接中止）。
# --------------------------------------------------------------------------------------------------
def check_manifest_field(label, value, cap, *, ngpu_prefix):
    if not value:
        die('hooks.manifest %s is empty' % label)
    if len(value.encode()) >= cap:
        die('hooks.manifest %s %r is %d bytes, the kernel buffer is %d'
            % (label, value, len(value.encode()), cap))
    if any(byte < 0x20 or byte == 0x7F for byte in value.encode()):
        die('hooks.manifest %s %r carries a control byte' % (label, value))
    if '..' in value:
        die('hooks.manifest %s %r contains ".."' % (label, value))
    if ngpu_prefix:
        if not value.startswith(NGPU_ROOT + '/') or len(value) <= len(NGPU_ROOT) + 1:
            die('hooks.manifest %s %r must start with %s/' % (label, value, NGPU_ROOT))
    elif not value.startswith('/'):
        die('hooks.manifest %s %r is not absolute' % (label, value))


def manifest_row(mount):
    name = mount.get('name', '')
    boot_arg = mount.get('boot_arg', '-')
    if not NAME_RE.match(name):
        die('hooks.manifest name %r is not [a-z0-9._-]{1,31}' % name)
    if boot_arg != '-' and not BOOT_ARG_RE.match(boot_arg):
        die('hooks.manifest boot_arg %r is not "-" or [A-Za-z0-9._-]{1,31}' % boot_arg)
    src = mount.get('src', '')
    if not src or src.startswith('/') or '..' in src:
        die('hooks.manifest src %r must be a plain path below %s' % (src, NGPU_ROOT))
    fields = [name, boot_arg, NGPU_ROOT + '/' + src]
    for key in ('target', 'keeper', 'probe'):
        value = mount.get(key)
        if not isinstance(value, str):
            die('hooks.manifest mount %r has no %s' % (name, key))
        fields.append(value)
    check_manifest_field('src', fields[2], 160, ngpu_prefix=True)
    check_manifest_field('target', fields[3], 224, ngpu_prefix=False)
    check_manifest_field('keeper', fields[4], 160, ngpu_prefix=False)
    check_manifest_field('probe', fields[5], 160, ngpu_prefix=False)
    return fields


def build_manifest(units):
    rows = []
    for unit in units:
        if unit['upstream_mounted']:
            if unit['mounts']:
                die('unit %r is upstream_mounted but declares [[mounts]]; the upstream patch owns '
                    'those mount points' % unit['id'])
            continue
        for mount in unit['mounts']:
            rows.append((unit['id'], manifest_row(mount)))
    text = ''.join('\t'.join(fields) + '\n' for _unit, fields in rows)
    return (MANIFEST_HEADER + text).encode(), rows


def parse_manifest(blob):
    """自带的读回校验：解析器与 SysHookManifest.h 同规则，用来证明写出去的清单自己读得回来。"""
    lines = blob.decode().splitlines()
    if not lines or lines[0] != MANIFEST_MAGIC:
        die('hooks.manifest magic line is not %r' % MANIFEST_MAGIC)
    rows = []
    for line in lines[1:]:
        if not line or line.startswith('#'):
            continue
        fields = line.split('\t')
        if len(fields) != 6:
            die('hooks.manifest row has %d columns: %r' % (len(fields), line))
        rows.append(fields)
    return rows


# --------------------------------------------------------------------------------------------------
# profile / 单元装载。
# --------------------------------------------------------------------------------------------------
def load_toml(path):
    try:
        return tomllib.loads(Path(path).read_text())
    except OSError as error:
        die('cannot read %s: %s' % (rel(path), error))
    except tomllib.TOMLDecodeError as error:
        die('%s is not valid TOML: %s' % (rel(path), error))


def load_profile(profile_dir, profile):
    data = load_toml(profile_dir / 'profile.toml')
    if data.get('schema_version') != 1:
        die('profile.toml schema_version is %r, want 1' % data.get('schema_version'))
    os_name = data.get('os_name')
    for label, value in (('directory name', profile_dir.name), ('board os_profile', profile)):
        if os_name != value:
            die('profile.toml os_name %r != %s %r (one image, one profile: refuse before writing '
                'any byte)' % (os_name, label, value))
    if data.get('page_size') != 4096:
        die('profile.toml page_size is %r, want 4096' % data.get('page_size'))
    cache = data.get('launchd_cache')
    if not isinstance(cache, dict):
        die('profile.toml has no [launchd_cache] table')
    for key in ('stock_plist', 'stock_sha256', 'stock_cdhash', 'stock_ident', 'stock_version',
                'stock_flags', 'stock_runtime', 'merged_ident', 'merged_version', 'merged_flags',
                'merged_runtime', 'dst_plist', 'dst_sig'):
        if key not in cache:
            die('profile.toml [launchd_cache] has no %r' % key)
    if not HEX40.match(str(cache['stock_cdhash'])):
        die('profile.toml stock_cdhash %r is not 40 hex' % cache['stock_cdhash'])
    data['_dir'] = profile_dir
    return data


def resolve_src(profile, spec):
    text = str(spec)
    unixnu = profile.get('unixnu_dir', '../UniXNU')
    if text.startswith('{unixnu}/'):
        text = unixnu + '/' + text[len('{unixnu}/'):]
    path = Path(text)
    return path if path.is_absolute() else (REPO / path)


def load_unit(profile, path):
    data = load_toml(path)
    unit = data.get('unit')
    if not isinstance(unit, dict):
        die('%s has no [unit] table' % rel(path))
    unit_id = unit.get('id')
    if unit_id != path.stem:
        die('%s declares id %r; the file name must be the unit id' % (rel(path), unit_id))
    priority = unit.get('priority')
    if not isinstance(priority, int) or isinstance(priority, bool):
        die('%s: [unit].priority must be an integer' % rel(path))

    def norm_file(raw, where):
        if not isinstance(raw, dict):
            die('%s: %s entry must be a table' % (rel(path), where))
        dst = raw.get('dst')
        if not isinstance(dst, str) or not dst:
            die('%s: %s entry has no dst' % (rel(path), where))
        if dst.startswith('/') or '..' in dst:
            die('%s: %s dst %r must be relative and free of ".."' % (rel(path), where, dst))
        if dst.startswith('xpc/') or dst == profile.get('addon_manifest_entry'):
            die('%s: %s %r is owned by the composer, a unit must not ship it'
                % (rel(path), where, dst))
        mode = raw.get('mode')
        if not isinstance(mode, int) or isinstance(mode, bool):
            die('%s: %s %r needs an integer mode' % (rel(path), where, dst))
        has_src, has_inline = 'src' in raw, 'inline' in raw
        if has_src == has_inline:
            die('%s: %s %r needs exactly one of src/inline' % (rel(path), where, dst))
        trust = bool(raw.get('trust', False))
        category = raw.get('category')
        if trust and category not in (0, 7):
            die('%s: %s %r sets trust = true but category is %r (want 0 or 7)'
                % (rel(path), where, dst, category))
        return {'dst': dst, 'mode': mode, 'src': raw.get('src'),
                'inline': raw.get('inline'), 'trust': trust, 'category': category}

    files = [norm_file(raw, '[[files]]') for raw in data.get('files', [])]
    inline_files = [norm_file(raw, '[[inline_files]]') for raw in data.get('inline_files', [])]
    from_addons = []
    for raw in data.get('from_addon', []):
        if not isinstance(raw, dict) or not isinstance(raw.get('src'), str):
            die('%s: [[from_addon]] needs a src' % rel(path))
        from_addons.append({'src': raw['src']})

    mounts = []
    for raw in data.get('mounts', []):
        if not isinstance(raw, dict):
            die('%s: [[mounts]] entry must be a table' % rel(path))
        mounts.append({key: raw.get(key) for key in
                       ('name', 'boot_arg', 'src', 'target', 'keeper', 'probe')})

    trust_entries = []
    for raw in data.get('trust_entries', []):
        if not isinstance(raw, dict) or not isinstance(raw.get('name'), str) \
                or not isinstance(raw.get('entry'), str):
            die('%s: [[trust_entries]] needs name and entry' % rel(path))
        if raw.get('category') not in (0, 7):
            die('%s: trust entry %r category is %r (want 0 or 7)'
                % (rel(path), raw['name'], raw.get('category')))
        trust_entries.append({'name': raw['name'], 'entry': raw['entry'],
                              'category': raw['category']})

    launchd = data.get('launchd', {})
    if launchd and not isinstance(launchd, dict):
        die('%s: [launchd] must be a table' % rel(path))
    for key in ('set_fields', 'strip_mach_services', 'add_jobs'):
        if key in launchd and not isinstance(launchd[key], list):
            die('%s: launchd.%s must be an array of tables' % (rel(path), key))

    return {'id': unit_id, 'priority': priority, 'path': path,
            'builder': unit.get('builder'),
            'upstream_mounted': bool(unit.get('upstream_mounted', False)),
            'files': files, 'inline_files': inline_files, 'from_addons': from_addons,
            'mounts': mounts, 'trust_entries': trust_entries, 'launchd': launchd}


def load_units(profile, hooks_cfg, profile_dir):
    enabled = hooks_cfg.get('enabled')
    if enabled is None:
        die('board.toml [os_overrides."%s".hooks] has no enabled list' % profile['os_name'])
    if not isinstance(enabled, list) or not enabled:
        die('board.toml hooks.enabled must be a non-empty list')
    declared_dir = hooks_cfg.get('profile_dir')
    if declared_dir:
        declared = (REPO / declared_dir).resolve()
        if declared != profile_dir.resolve():
            die('board.toml hooks.profile_dir %r is not %s' % (declared_dir, rel(profile_dir)))
    units, ids = [], set()
    for unit_id in enabled:
        path = profile_dir / (unit_id + '.toml')
        if not path.is_file():
            die('board.toml enables unit %r but %s does not exist' % (unit_id, rel(path)))
        unit = load_unit(profile, path)
        if unit['id'] in ids:
            die('unit %r is enabled twice' % unit['id'])
        ids.add(unit['id'])
        units.append(unit)
    units.sort(key=lambda item: (item['priority'], item['id']))
    seen = set()
    for unit in units:
        key = (unit['priority'], unit['id'])
        if key in seen:
            die('two units share (priority, id) %r' % (key,))
        seen.add(key)
    return units


# --------------------------------------------------------------------------------------------------
# 单元 builder（可选）：只允许写 build/hooks/stage/<unit>/，绝不碰 addon 或 launchd.plist。
# --------------------------------------------------------------------------------------------------
def run_builders(units):
    for unit in units:
        builder = unit['builder']
        if not builder:
            continue
        path = resolve_src({'unixnu_dir': '../UniXNU'}, builder)
        if not path.is_file():
            die('unit %r declares builder %r, which does not exist' % (unit['id'], builder))
        stage = REPO / DEFAULT_OUT_DIR / 'stage' / unit['id']
        stage.mkdir(parents=True, exist_ok=True)
        print('builder: %s -> %s' % (rel(path), rel(stage)))
        interpreter = ['bash'] if path.suffix == '.sh' else ['python3']
        run(interpreter + [str(path)], cwd=REPO)


# --------------------------------------------------------------------------------------------------
# 文件装载：单元文件 → addon 条目（顺序 = 单元声明顺序，即黄金基线的条目顺序）。
# --------------------------------------------------------------------------------------------------
def stage_entries(profile, units):
    entries = []
    for unit in units:
        for item in unit['files'] + unit['inline_files']:
            if item['src'] is not None:
                path = resolve_src(profile, item['src'])
                if not path.is_file():
                    die('unit %r: source %s does not exist (build it first)'
                        % (unit['id'], rel(path)))
                body = path.read_bytes()
            else:
                body = item['inline'].encode()
            entries.append({'name': item['dst'], 'mode': item['mode'], 'body': body,
                            'unit': unit['id']})
        for item in unit['from_addons']:
            path = resolve_src(profile, item['src'])
            if not path.is_file():
                die('unit %r: from_addon %s does not exist' % (unit['id'], rel(path)))
            for name, mode, body in read_addon(path):
                entries.append({'name': name, 'mode': mode, 'body': body, 'unit': unit['id']})
    return entries


# --------------------------------------------------------------------------------------------------
# launchd delta：从只读 stock 起步，按 (priority, unit_id) 一次性施加。
# --------------------------------------------------------------------------------------------------
def apply_set_fields(jobs, stock_jobs, unit_id, delta):
    key = delta.get('job_key')
    if not isinstance(key, str) or key not in jobs:
        die('unit %r: launchd.set_fields job_key %r is not in the stock cache' % (unit_id, key))
    values = delta.get('values')
    if not isinstance(values, dict) or not values:
        die('unit %r: launchd.set_fields %s has no values' % (unit_id, key))
    job = dict(jobs[key])
    for field, value in values.items():
        job[field] = value
    jobs[key] = job
    return set(values)


def apply_strip_mach_services(jobs, stock_jobs, unit_id, delta):
    key = delta.get('job_key')
    if not isinstance(key, str) or key not in jobs:
        die('unit %r: launchd.strip_mach_services job_key %r is not in the stock cache'
            % (unit_id, key))
    remove = delta.get('remove')
    assert_remaining = delta.get('assert_remaining')
    if not isinstance(remove, list) or not remove:
        die('unit %r: launchd.strip_mach_services %s has no remove list' % (unit_id, key))
    if not isinstance(assert_remaining, list):
        die('unit %r: launchd.strip_mach_services %s has no assert_remaining list (the exact '
            'post-condition is mandatory)' % (unit_id, key))
    job = jobs[key]
    mach = job.get('MachServices')
    if not isinstance(mach, dict):
        die('unit %r: %s carries no MachServices dictionary' % (unit_id, key))
    missing = [name for name in remove if name not in mach]
    if missing:
        die('unit %r: %s has no Mach name %s to remove (the stock job changed)'
            % (unit_id, key, ', '.join(missing)))
    remaining = {name: value for name, value in mach.items() if name not in remove}
    if sorted(remaining) != sorted(assert_remaining):
        die('unit %r: %s would keep Mach names %s, but the declaration asserts exactly %s: a new '
            'OS name must be triaged, not booted'
            % (unit_id, key, sorted(remaining) or 'none', sorted(assert_remaining)))
    stripped = dict(job)
    stripped['MachServices'] = remaining
    jobs[key] = stripped
    return {'MachServices'}


def apply_add_jobs(jobs, stock_jobs, unit_id, delta):
    key = delta.get('key')
    body = delta.get('body')
    if not isinstance(key, str) or not isinstance(body, dict):
        die('unit %r: launchd.add_jobs needs key and body' % unit_id)
    if key in stock_jobs:
        die('unit %r: launchd.add_jobs %r collides with a stock job' % (unit_id, key))
    if key in jobs:
        die('unit %r: launchd.add_jobs %r was already added by an earlier unit (priority order '
            'is the tie-breaker, ids must not share a job)' % (unit_id, key))
    label = body.get('Label')
    if not isinstance(label, str) or not label.startswith('org.unixnu.'):
        die('unit %r: new job %r Label %r must start with "org.unixnu."' % (unit_id, key, label))
    jobs[key] = dict(body)
    return set()


def apply_launchd(profile, units):
    cache = profile['launchd_cache']
    stock_path = REPO / cache['stock_plist']
    if not stock_path.is_file():
        die('stock launchd.plist %s is missing (mount the 21H461 image and copy it)' % rel(stock_path))
    stock = stock_path.read_bytes()
    stock_cdhash = check_stock_cdhash(stock, cache)

    original = plistlib.loads(stock)
    if original.get('VersionNumber') != 7 or 'LaunchDaemons' not in original:
        die('unexpected launchd.plist schema (expected VersionNumber=7 with LaunchDaemons)')
    stock_jobs = original['LaunchDaemons']
    jobs = dict(stock_jobs)
    touched, added = {}, []

    for unit in units:
        launchd = unit['launchd'] or {}
        for delta in launchd.get('set_fields', []):
            touched.setdefault(delta['job_key'], set()).update(
                apply_set_fields(jobs, stock_jobs, unit['id'], delta))
        for delta in launchd.get('strip_mach_services', []):
            touched.setdefault(delta['job_key'], set()).update(
                apply_strip_mach_services(jobs, stock_jobs, unit['id'], delta))
        for delta in launchd.get('add_jobs', []):
            apply_add_jobs(jobs, stock_jobs, unit['id'], delta)
            added.append(delta['key'])

    merged = dict(original)
    merged['LaunchDaemons'] = jobs
    data = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    verify_launchd(original, data, touched, added)

    sig, cdhash = build_detached_codesig(data, cache['merged_ident'],
                                         version=cache['merged_version'],
                                         flags=cache['merged_flags'],
                                         page_shift=cache.get('page_shift', 12),
                                         runtime=cache['merged_runtime'])
    return {'data': data, 'sig': sig, 'cdhash': cdhash, 'stock_cdhash': stock_cdhash,
            'stock_jobs': len(stock_jobs), 'jobs': len(jobs), 'added': added,
            'touched': touched}


def verify_launchd(original, data, touched, added):
    """写盘前的反向自证：唯一的期望差异外，每一个 stock job 都必须逐键原样回来。"""
    verify = plistlib.loads(data)
    if verify.get('VersionNumber') != original.get('VersionNumber'):
        die('merged cache VersionNumber changed')
    for key, value in original.items():
        if key != 'LaunchDaemons' and verify[key] != value:
            die('merged cache changed the top-level key %r' % key)
    jobs = verify['LaunchDaemons']
    if len(jobs) != len(original['LaunchDaemons']) + len(added):
        die('merged cache has %d jobs, expected %d'
            % (len(jobs), len(original['LaunchDaemons']) + len(added)))
    for key, job in original['LaunchDaemons'].items():
        merged_job = jobs.get(key)
        if merged_job is None:
            die('merged cache lost the stock job %s' % key)
        if key in touched:
            if set(merged_job) != set(job):
                die('%s: the delta added or dropped a job key (%s)'
                    % (key, sorted(set(merged_job) ^ set(job))))
            for field, value in job.items():
                if field in touched[key]:
                    continue
                if merged_job[field] != value:
                    die('%s: %s changed; only %s may be touched by a launchd delta'
                        % (key, field, sorted(touched[key])))
        elif merged_job != job:
            die('merged cache changed the untouched stock job %s' % key)
    for key in added:
        if key not in jobs:
            die('merged cache lost the new job %s' % key)


# --------------------------------------------------------------------------------------------------
# trust 清单：每条 CDHash 都从**将要打进 addon 的那份字节**里读出来（临时文件 + codesign + 内嵌
# CodeDirectory 双读），因此永远不会出现硬编码过期哈希。
# --------------------------------------------------------------------------------------------------
def collect_trust(profile, units, entries, launchd):
    by_name = {}
    for entry in entries:
        by_name.setdefault(entry['name'], entry)
    claims = []
    for unit in units:
        for item in unit['files']:
            if item['trust']:
                claims.append({'name': Path(item['dst']).name, 'entry': item['dst'],
                               'category': item['category'], 'unit': unit['id']})
        for item in unit['trust_entries']:
            claims.append({'name': item['name'], 'entry': item['entry'],
                           'category': item['category'], 'unit': unit['id']})
    if launchd:
        claims.append({'name': 'launchd.plist',
                       'cdhash': launchd['cdhash'],
                       'category': int(profile['launchd_cache'].get('category', 0)),
                       'unit': 'composer'})

    resolved, order = {}, []
    for claim in claims:
        if 'entry' in claim and claim['entry'] not in by_name:
            die('unit %r: trust entry %r names %r, which no unit ships'
                % (claim['unit'], claim['name'], claim['entry']))
        if 'cdhash' in claim:
            cdhash = claim['cdhash']
            source = claim['name']
        else:
            entry = by_name[claim['entry']]
            with tempfile.TemporaryDirectory() as tmp:
                probe = Path(tmp) / Path(claim['entry']).name
                probe.write_bytes(entry['body'])
                cdhash = codesign_cdhash(probe)
            source = claim['entry']
        if cdhash in resolved:
            previous = resolved[cdhash]
            if previous['category'] != claim['category']:
                die('CDHash %s is claimed as category %d (%s) and category %d (%s)'
                    % (cdhash, previous['category'], previous['name'],
                       claim['category'], claim['name']))
            if previous['name'] != claim['name']:
                print('note: %s and %s share CDHash %s; listed once'
                      % (previous['name'], claim['name'], cdhash))
            continue
        resolved[cdhash] = {'name': claim['name'], 'cdhash': cdhash,
                            'category': claim['category'], 'source': source}
        order.append(cdhash)
    return [resolved[cdhash] for cdhash in order]


# --------------------------------------------------------------------------------------------------
# 编排主流程。
# --------------------------------------------------------------------------------------------------
def board_config():
    path = REPO / 'board.toml'
    if not path.is_file():
        die('board.toml is missing from %s' % REPO)
    return load_toml(path)


def compose(profile_name=None):
    board = board_config()
    board_profile = (board.get('board') or {}).get('os_profile')
    profile = profile_name or board_profile
    if not profile:
        die('board.toml has no [board].os_profile and --profile was not passed')
    hooks_cfg = (((board.get('os_overrides') or {}).get(profile) or {}).get('hooks') or {})
    if not hooks_cfg:
        die('board.toml has no [os_overrides."%s".hooks] table' % profile)
    profile_dir = REPO / hooks_cfg['profile_dir'] if hooks_cfg.get('profile_dir') \
        else REPO / 'package/core/SysHook/hooks' / profile
    profile_doc = load_profile(profile_dir, profile)
    if board_profile and profile != board_profile:
        print('note: --profile %s overrides board.toml [board].os_profile %r'
              % (profile, board_profile))

    units = load_units(profile_doc, hooks_cfg, profile_dir)
    run_builders(units)
    entries = stage_entries(profile_doc, units)

    has_delta = any(unit['launchd'] for unit in units)
    launchd = None
    if has_delta:
        launchd = apply_launchd(profile_doc, units)
        cache = profile_doc['launchd_cache']
        entries.append({'name': cache['dst_plist'], 'mode': 0o644,
                        'body': launchd['data'], 'unit': 'composer'})
        entries.append({'name': cache['dst_sig'], 'mode': 0o644,
                        'body': launchd['sig'], 'unit': 'composer'})

    manifest, rows = build_manifest(units)
    if parse_manifest(manifest) != [[field for field in row] for _unit, row in rows]:
        die('hooks.manifest does not read back the way it was written')
    entries.append({'name': profile_doc['addon_manifest_entry'],
                    'mode': profile_doc['addon_manifest_mode'],
                    'body': manifest, 'unit': 'composer'})

    blob = write_addon(entries)
    validate_addon(blob, entries)

    budget = int(profile_doc['addon_budget_mib']) * 1024 * 1024
    if len(blob) > budget:
        print_byte_bill(profile_doc, entries, blob)
        die('addon is %d bytes, over the %d MiB budget (the 160 MiB payload FAT would be written '
            'first and mcopy would fail)' % (len(blob), profile_doc['addon_budget_mib']))

    trust = collect_trust(profile_doc, units, entries, launchd)
    return {'profile': profile, 'profile_doc': profile_doc, 'units': units,
            'entries': entries, 'blob': blob, 'manifest': manifest, 'rows': rows,
            'launchd': launchd, 'trust': trust, 'budget': budget}


def print_byte_bill(profile_doc, entries, blob):
    order, stats = [], {}
    for entry in entries:
        unit = entry['unit']
        if unit not in stats:
            order.append(unit)
            stats[unit] = [0, 0, 0]
        stats[unit][0] += len(entry['body'])
        stats[unit][1] += len(zlib.compress(entry['body'], 9))
        stats[unit][2] += 1
    print('byte bill (per unit, raw -> zlib -9, entries):')
    for unit in order:
        raw, packed, count = stats[unit]
        print('  %-22s %10d -> %10d  %2d' % (unit, raw, packed, count))
    budget = int(profile_doc['addon_budget_mib']) * 1024 * 1024
    fat = int(profile_doc['payload_fat_mib']) * 1024 * 1024
    print('  addon: %d B (%.2f MiB) of %d B (%d MiB budget) = %.1f%%, %d B headroom'
          % (len(blob), len(blob) / 1048576, budget, profile_doc['addon_budget_mib'],
             100.0 * len(blob) / budget, budget - len(blob)))
    print('  payload FAT red line: %d MiB -> the addon leaves %.1f MiB for kernel + seed + trust'
          % (profile_doc['payload_fat_mib'], (fat - len(blob)) / 1048576))


def trust_manifest_text(result):
    profile_doc = result['profile_doc']
    out_dir = REPO / DEFAULT_OUT_DIR
    addon_path = out_dir / (result['profile'] + '-addon.bin')
    doc = {
        'schema_version': 1,
        'os_profile': result['profile'],
        'addon_path': rel(addon_path),
        'addon_sha256': sha256(result['blob']),
        'base_bundle': profile_doc['base_trust_bundle'],
        'entries': [{'name': entry['name'], 'cdhash': entry['cdhash'],
                     'category': entry['category']} for entry in result['trust']],
    }
    return json.dumps(doc, indent=2) + '\n'


def hooks_env_text(result):
    out_dir = (REPO / DEFAULT_OUT_DIR).resolve()
    lines = [
        '# generated by scripts/dagu/compose-hooks.py —— do not edit by hand.',
        '# build-boot.sh parses exactly these three keys (it never sources this file):',
        '#   HOOKS_ENV=build/hooks/hooks-build.env bash _work/tools/build/build-boot.sh',
        'export GPU_ADDON="%s"' % (out_dir / (result['profile'] + '-addon.bin')),
        'export HOOKS_TRUST_MANIFEST="%s"' % (out_dir / 'hooks-trust.json'),
        '# regenerated by build-dagu-owner-trust.py --manifest from the manifest above:',
        'export OWNER_TRUST_BUNDLE="%s"' % (out_dir / 'owner-trust.bundle'),
    ]
    return '\n'.join(lines) + '\n'


def write_outputs(result, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    addon_path = out_dir / (result['profile'] + '-addon.bin')
    trust_path = out_dir / 'hooks-trust.json'
    env_path = out_dir / 'hooks-build.env'
    addon_path.write_bytes(result['blob'])
    trust_path.write_text(trust_manifest_text(result))
    env_path.write_text(hooks_env_text(result))
    env_path.chmod(0o644)
    return {'addon': addon_path, 'trust': trust_path, 'env': env_path}


def report(result, outputs):
    launchd = result['launchd']
    print('profile      %s (%d units, %d entries)' % (result['profile'], len(result['units']),
                                                      len(result['entries'])))
    print('entries      %s' % ', '.join(unit['id'] for unit in result['units']))
    print('hooks.manifest %d rows: %s' % (len(result['rows']),
                                          ', '.join(fields[0] for _unit, fields in result['rows'])))
    if launchd:
        print('launchd      stock jobs %d -> %d (+%d), stock CDHash %s'
              % (launchd['stock_jobs'], launchd['jobs'], len(launchd['added']),
                 launchd['stock_cdhash']))
        print('launchd      merged CDHash %s (%d B plist, %d B sig)'
              % (launchd['cdhash'], len(launchd['data']), len(launchd['sig'])))
        for key in launchd['added']:
            print('launchd      new job %s' % key)
    print('trust        %d CDHashes: %s'
          % (len(result['trust']),
             ', '.join('%s=%d' % (entry['name'], entry['category'])
                       for entry in result['trust'])))
    print_byte_bill(result['profile_doc'], result['entries'], result['blob'])
    for label, path in outputs.items():
        print('wrote        %-6s %s (%d B)' % (label, rel(path), path.stat().st_size))


# --------------------------------------------------------------------------------------------------
# --check：重新编排一遍，和磁盘上已有的三个交付件逐字节比对（只读、不写）。
# --------------------------------------------------------------------------------------------------
def check(result):
    out_dir = REPO / DEFAULT_OUT_DIR
    expected = {
        'addon': (out_dir / (result['profile'] + '-addon.bin'), result['blob']),
        'trust': (out_dir / 'hooks-trust.json', trust_manifest_text(result).encode()),
        'env': (out_dir / 'hooks-build.env', hooks_env_text(result).encode()),
    }
    stale = []
    for label, (path, want) in expected.items():
        if not path.is_file():
            stale.append('%s is missing (%s)' % (label, rel(path)))
        elif path.read_bytes() != want:
            stale.append('%s is stale (%s)' % (label, rel(path)))
    if stale:
        for line in stale:
            print('check: ' + line)
        die('%d of 3 deliverables are out of date; rerun without --check' % len(stale))
    print('check: addon / hooks-trust.json / hooks-build.env are in sync with the declarations')
    print('check: addon %d B, %d entries, sha256 %s'
          % (len(result['blob']), len(result['entries']), sha256(result['blob'])))
    return 0


# --------------------------------------------------------------------------------------------------
# --verify-golden：与现设备黄金基线逐条比对（addon 28 条 + trust 11 条）。
# --------------------------------------------------------------------------------------------------
def parse_owner_bundle(path):
    blob = Path(path).read_bytes()
    count = struct.unpack_from('<I', blob, 0)[0]
    if not 1 <= count <= 1024 or len(blob) < 4 + 4 * count:
        die('%s: owner trust bundle module table is invalid' % rel(path))
    starts = list(struct.unpack_from('<%dI' % count, blob, 4))
    module = blob[starts[0]:starts[1] if count > 1 else len(blob)]
    version, entry_count = struct.unpack_from('<I', module, 0)[0], struct.unpack_from('<I', module, 20)[0]
    if version != 2:
        die('%s: owner module version %d, want 2' % (rel(path), version))
    if len(module) != 24 + 24 * entry_count:
        die('%s: owner module is %d B, expected 24 + 24 x %d'
            % (rel(path), len(module), entry_count))
    entries = []
    for index in range(entry_count):
        raw = module[24 + 24 * index:24 + 24 * (index + 1)]
        entries.append({'cdhash': raw[:20].hex(), 'hash_type': raw[20],
                        'flags': raw[21], 'category': raw[22]})
    return entries


def verify_golden(result, golden_path, golden_trust):
    launchd = result['launchd']
    if launchd is None:
        die('the profile declares no launchd delta; there is no merged cache to verify')
    produced = read_addon_bytes(result['blob'])
    golden = read_addon(golden_path)
    print('golden       %s (%d entries)' % (rel(golden_path), len(golden)))
    print('produced     %d entries' % len(produced))
    if len(produced) != len(golden) + 1:
        die('produced addon has %d entries, expected the %d golden ones + hooks.manifest'
            % (len(produced), len(golden)))
    failures = 0
    for index, (want, got) in enumerate(zip(golden, produced), start=1):
        name, mode, body = want
        got_name, got_mode, got_body = got['name'], got['mode'], got['body']
        if (name, mode, sha256(body)) != (got_name, got_mode, sha256(got_body)):
            failures += 1
            print('  MISMATCH %2d %s (mode %#o) vs %s (mode %#o) %s->%s'
                  % (index, name, mode, got_name, got_mode, sha256(body)[:16],
                     sha256(got_body)[:16]))
        else:
            print('  ok %2d %04o %9d %s %s' % (index, mode, len(body), sha256(body)[:16], name))
    if failures:
        die('%d of %d golden entries differ' % (failures, len(golden)))
    extra = produced[len(golden):]
    if len(extra) != 1 or extra[0]['name'] != result['profile_doc']['addon_manifest_entry']:
        die('the 29th entry is %s, expected %s'
            % (extra[0]['name'] if extra else 'nothing',
               result['profile_doc']['addon_manifest_entry']))
    manifest_entry = extra[0]
    rows = parse_manifest(manifest_entry['body'])
    print('  ok 29 %04o %9d %s %s (%d mount rows)'
          % (manifest_entry['mode'], len(manifest_entry['body']),
             sha256(manifest_entry['body'])[:16], manifest_entry['name'], len(rows)))
    if [row[0] for row in rows] != ['audio.hal', 'lockdown', 'bt.lib', 'bt.bin', 'wifi.bin',
                                    'wifi.xpc']:
        die('hooks.manifest rows are %s, expected the six golden mounts'
            % [row[0] for row in rows])
    bt_bin = [row for row in rows if row[0] == 'bt.bin'][0]
    if bt_bin[5] != '/usr/sbin/BlueTool':
        die('bt.bin probe is %r, must be /usr/sbin/BlueTool' % bt_bin[5])

    by_name = {entry['name']: entry for entry in produced}
    plist = by_name['xpc/launchd.plist']
    sig = by_name['xpc/launchd.plist.sig']
    cdhash = launchd['cdhash']
    print('  xpc/launchd.plist      plist_sha256=%s' % sha256(plist['body']))
    print('  xpc/launchd.plist.sig  sig_sha256=%s' % sha256(sig['body']))
    print('  launchd CDHash         %s' % cdhash)
    for label, value, want, prefix_only in (
            ('plist_sha256', sha256(plist['body']), GOLDEN_PLIST_SHA256, False),
            ('sig_sha256', sha256(sig['body']), GOLDEN_SIG_SHA256_PREFIX, True),
            ('cdhash', cdhash, GOLDEN_CDHASH, False)):
        if (not value.startswith(want)) if prefix_only else (value != want):
            die('%s is %s, the device golden baseline says %s' % (label, value, want))
    print('  golden plist/sig/CDHash: bit-identical')

    golden_entries = parse_owner_bundle(golden_trust)
    produced_trust = {(entry['cdhash'], entry['category']) for entry in result['trust']}
    golden_set = {(entry['cdhash'], entry['category']) for entry in golden_entries}
    print('golden trust  %s (%d entries)' % (rel(golden_trust), len(golden_entries)))
    for entry in sorted(golden_set):
        mark = 'ok ' if entry in produced_trust else 'MISSING'
        print('  %s %s cat=%d' % (mark, entry[0], entry[1]))
    if produced_trust != golden_set:
        die('hooks-trust.json is not the device trust set: extra %s, missing %s'
            % (sorted(produced_trust - golden_set), sorted(golden_set - produced_trust)))
    print('  all %d (cdhash, category) pairs match the device bundle' % len(golden_set))
    return 0


def read_addon_bytes(blob):
    return [{'name': name, 'mode': mode, 'body': body}
            for name, mode, body in parse_addon(blob)]


# --------------------------------------------------------------------------------------------------
# --self-test：全部护栏在临时目录里跑一遍（不往工作区写一个字节）。
# --------------------------------------------------------------------------------------------------
def self_test():
    passes = 0

    def ok(condition, label):
        nonlocal passes
        if not condition:
            die('self-test failed: ' + label)
        passes += 1
        print('  ok  %s' % label)

    def refuses(fn, needle, label):
        nonlocal passes
        try:
            fn()
        except SystemExit as error:
            text = str(error)
            if needle not in text:
                die('self-test: %s raised %r, expected %r' % (label, text, needle))
            passes += 1
            print('  ok  %s (refused: %s)' % (label, needle))
            return
        die('self-test: %s was accepted, it must be refused' % label)

    print('self-test: addon gates (the four kernel checks)')
    good = {'name': 'a/b', 'mode': 0o644, 'body': b'x'}
    blob = write_addon([good])
    validate_addon(blob, [good])
    ok(blob[:8] == b'NGPUADD2' and struct.unpack_from('<Q', blob, 16)[0] == len(blob),
       'a valid single-entry addon round-trips its total field')
    refuses(lambda: validate_addon(write_addon([{'name': '../escape', 'mode': 0o644,
                                                 'body': b'x'}]),
                                  [{'name': '../escape', 'mode': 0o644, 'body': b'x'}]),
            'contains ".."', 'a ".." path')
    refuses(lambda: validate_addon(write_addon([{'name': '/abs', 'mode': 0o644, 'body': b'x'}]),
                                  [{'name': '/abs', 'mode': 0o644, 'body': b'x'}]),
            'leading /', 'a leading / path')
    long_name = 'a' * 160
    refuses(lambda: validate_addon(write_addon([{'name': long_name, 'mode': 0o644,
                                                 'body': b'x'}]),
                                  [{'name': long_name, 'mode': 0o644, 'body': b'x'}]),
            'name bytes', 'a 161-byte name')
    refuses(lambda: validate_addon(write_addon([{'name': 'a/b', 'mode': 0o1777,
                                                 'body': b'x'}]),
                                  [{'name': 'a/b', 'mode': 0o1777, 'body': b'x'}]),
            'mode 0o1777', 'a mode with bits outside 0777')
    refuses(lambda: validate_addon(write_addon([good, good]), [good, good]),
            'duplicate addon entry', 'the same path twice')
    refuses(lambda: validate_addon(write_addon([]), []), 'entry count 0', 'an empty addon')

    print('self-test: hooks.manifest format (SysHookManifest.h rules)')
    units = [{'id': 'demo', 'upstream_mounted': False,
              'mounts': [{'name': 'demo.one', 'boot_arg': '-', 'src': 'demo-bin',
                          'target': '/usr/libexec', 'keeper': '/usr/libexec/amfid',
                          'probe': '/usr/libexec/demo'}]}]
    manifest, rows = build_manifest(units)
    ok(manifest.startswith(MANIFEST_MAGIC.encode() + b'\n'), 'the magic line comes first')
    ok(rows[0][1] == ['demo.one', '-', '/private/var/ngpu/demo-bin', '/usr/libexec',
                      '/usr/libexec/amfid', '/usr/libexec/demo'], 'a row has exactly six TAB fields')
    ok(parse_manifest(manifest) == [rows[0][1]], 'the parser reads the row back')
    ok(b'name\tboot_arg\tsrc\ttarget\tkeeper\tprobe' in manifest,
       'the column legend documents TAB separation')
    refuses(lambda: build_manifest([{'id': 'demo', 'upstream_mounted': False,
                                     'mounts': [{'name': 'Demo', 'boot_arg': '-',
                                                 'src': 'demo-bin', 'target': '/usr/libexec',
                                                 'keeper': '/usr/libexec/amfid',
                                                 'probe': '/usr/libexec/demo'}]}]),
            'name', 'an upper-case mount name')
    refuses(lambda: build_manifest([{'id': 'demo', 'upstream_mounted': False,
                                     'mounts': [{'name': 'demo.one', 'boot_arg': '-',
                                                 'src': '/absolute', 'target': '/usr/libexec',
                                                 'keeper': '/usr/libexec/amfid',
                                                 'probe': '/usr/libexec/demo'}]}]),
            'plain path', 'a src with a leading /')
    refuses(lambda: build_manifest([{'id': 'demo', 'upstream_mounted': False,
                                     'mounts': [{'name': 'demo.one', 'boot_arg': '-',
                                                 'src': 'demo-bin', 'target': '/' + 'd' * 230,
                                                 'keeper': '/usr/libexec/amfid',
                                                 'probe': '/usr/libexec/demo'}]}]),
            'kernel buffer', 'a 231-byte target')
    refuses(lambda: parse_manifest(MANIFEST_MAGIC.encode() + b'\na\tb\n'),
            'columns', 'a short row')

    print('self-test: assert_remaining is an exact post-condition')
    stock = {'/j': {'Label': 'j', 'MachServices': {'com.apple.fairplayd': 1,
                                                   'com.apple.fairplayd.versioned': 1,
                                                   'com.apple.fairplayd.xpc': 1,
                                                   'com.apple.unfreed': {'HostSpecialPort': 17}}}}
    jobs = dict(stock)
    apply_strip_mach_services(jobs, stock, 'demo',
                              {'job_key': '/j',
                               'remove': ['com.apple.fairplayd', 'com.apple.fairplayd.versioned',
                                          'com.apple.fairplayd.xpc'],
                               'assert_remaining': ['com.apple.unfreed']})
    ok(list(jobs['/j']['MachServices']) == ['com.apple.unfreed'],
       'the three fairplayd names leave, com.apple.unfreed stays')
    extra = dict(stock)
    extra['/j'] = dict(stock['/j'])
    extra['/j']['MachServices'] = dict(stock['/j']['MachServices'], **{'com.apple.new': 1})
    refuses(lambda: apply_strip_mach_services(extra, extra, 'demo',
                                              {'job_key': '/j',
                                               'remove': ['com.apple.fairplayd'],
                                               'assert_remaining': ['com.apple.unfreed']}),
            'must be triaged', 'an unexpected fifth Mach name')
    refuses(lambda: apply_strip_mach_services(dict(stock), stock, 'demo',
                                              {'job_key': '/j',
                                               'remove': ['com.apple.fairplayd'],
                                               'assert_remaining': ['com.apple.unfreed']}),
            'exactly', 'a declaration that forgets the fairplayd siblings')

    print('self-test: launchd merge is job-exact')
    original = {'VersionNumber': 7, 'LaunchDaemons': {
        '/a': {'Label': 'a', 'UserName': 'mobile'},
        '/b': {'Label': 'b', 'MachServices': {'x': 1}}}}
    jobs = dict(original['LaunchDaemons'])
    jobs['/a'] = dict(jobs['/a'], UserName='root')
    jobs['/c'] = {'Label': 'org.unixnu.demo', 'RunAtLoad': True}
    merged = dict(original)
    merged['LaunchDaemons'] = jobs
    verify_launchd(original, plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False),
                   {'/a': {'UserName'}}, ['/c'])
    ok(True, 'an untouched job + one set_fields + one add_jobs pass the reverse check')
    tampered = dict(jobs)
    tampered['/b'] = {'Label': 'b', 'MachServices': {'x': 2}}
    bad = dict(merged)
    bad['LaunchDaemons'] = tampered
    refuses(lambda: verify_launchd(original,
                                   plistlib.dumps(bad, fmt=plistlib.FMT_BINARY, sort_keys=False),
                                   {'/a': {'UserName'}}, ['/c']),
            'untouched stock job /b', 'a silently edited untouched job')
    refuses(lambda: apply_add_jobs(dict(original['LaunchDaemons']), original['LaunchDaemons'],
                                   'demo', {'key': '/a', 'body': {'Label': 'org.unixnu.x'}}),
            'collides with a stock job', 'an add_jobs that shadows a stock job')
    refuses(lambda: apply_add_jobs({}, {}, 'demo',
                                   {'key': '/z', 'body': {'Label': 'com.apple.evil'}}),
            'org.unixnu.', 'a new job without the org.unixnu. prefix')

    print('self-test: detached CodeDirectory')
    sig, cdhash = build_detached_codesig(b'hello', 'org.unixnu.demo',
                                         version=0x20400, flags=0x2)
    ok(HEX40.match(cdhash) and len(sig) > 100, 'the signature and 40-hex CDHash are produced')
    ok(struct.unpack_from('>I', sig, 0)[0] == 0xFADE0CC0, 'the superblob magic is CS_SuperBlob')
    again = build_detached_codesig(b'hello', 'org.unixnu.demo', version=0x20400, flags=0x2)[1]
    ok(again == cdhash, 'the same bytes always sign to the same CDHash')
    other = build_detached_codesig(b'hello!', 'org.unixnu.demo', version=0x20400, flags=0x2)[1]
    ok(other != cdhash, 'one changed byte changes the CDHash')

    print('self-test: reproducibility')
    first = compose()
    second = compose()
    ok(first['blob'] == second['blob'], 'two compositions in one process are bit-identical')
    ok(len(first['entries']) > len(first['units']),
       'the composition produced entries (units + composer-owned files)')
    ok(first['entries'][-1]['name'] == first['profile_doc']['addon_manifest_entry'],
       'the last entry is the runtime hooks.manifest')
    ok(sha256(first['blob']) == sha256(second['blob']), 'the addon sha256 is stable')

    print('self-test: PASS (%d checks)' % passes)
    return 0


# --------------------------------------------------------------------------------------------------
def main(argv=None):
    global DEFAULT_OUT_DIR
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--profile', help='OS profile (default: board.toml [board].os_profile)')
    parser.add_argument('--out-dir', default=DEFAULT_OUT_DIR,
                        help='output directory (default %s)' % DEFAULT_OUT_DIR)
    parser.add_argument('--check', action='store_true',
                        help='rebuild in memory and compare with the files on disk (writes nothing)')
    parser.add_argument('--self-test', action='store_true',
                        help='run every guard in a temporary directory and exit')
    parser.add_argument('--verify-golden', metavar='ADDON',
                        help='compare the produced addon with a device golden baseline')
    parser.add_argument('--golden-trust', metavar='BUNDLE',
                        default=DEFAULT_GOLDEN_TRUST,
                        help='owner trust bundle to compare against (default %(default)s)')
    args = parser.parse_args(argv)

    if args.out_dir != DEFAULT_OUT_DIR:
        DEFAULT_OUT_DIR = args.out_dir

    if args.self_test:
        return self_test()

    result = compose(args.profile)
    if args.check:
        return check(result)
    outputs = write_outputs(result, REPO / DEFAULT_OUT_DIR)
    report(result, outputs)
    if args.verify_golden:
        golden_trust = args.golden_trust.replace('{unixnu}', result['profile_doc']
                                                 .get('unixnu_dir', '../UniXNU'))
        golden_trust = Path(golden_trust)
        if not golden_trust.is_absolute():
            golden_trust = REPO / golden_trust
        if not golden_trust.is_file():
            die('golden owner trust bundle %s does not exist' % rel(golden_trust))
        return verify_golden(result, Path(args.verify_golden), golden_trust)
    return 0


if __name__ == '__main__':
    sys.exit(main())
