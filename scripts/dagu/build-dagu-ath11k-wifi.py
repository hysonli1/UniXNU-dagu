#!/usr/bin/env python3
"""Build the freestanding libDaguAth11kWifi.a for dagu (SM8250 / QCA6390) from the Ath12kWifi workspace.

The upstream `Ath12kWifi` checkout is the chip-agnostic half of the port: the Linux/FreeBSD shim
(`shim/`), the cfg80211/mac80211/MHI/QMI/crypto preparation scripts (`tools/prepare-*.py`,
`tools/apply-os-patches.py`) and the locked source versions in `tools/source-lock.json`. This script
overlays the dagu ath11k adapters from `package/drivers/Wifi/ath11k/` (the same five files j716f carries in
`package/wireless/ath11k/`, retargeted at QCA6390 instead of WCN7850) onto that workspace, stages the
generated trees, compiles every object for arm64-apple-ios17.0, namespaces every internal symbol
with the `_nwk` prefix, and emits one archive whose only global symbols are the `_nw_wifi_*`
control surface in KEEP_SYMBOLS.

Why ath11k and not the workspace's ath12k: dagu's WCN6855/QCA6390 is an ath11k part. The workspace's
own `src/nw_wifi.c` and `src/nw_debug.c` bind ath12k entry points and are therefore *not* compiled;
`src/nw_wifi_ath11k.c` and `src/nw_debug_ath11k.c` from package/drivers/Wifi/ath11k/ take their place.

Usage (host, macOS: needs an LLVM clang that accepts `-target arm64-apple-ios17.0 -mkernel`):

    # fetch the pinned Linux/supplicant sources once (they stay in build/dagu-wifi/Ath12kWifi/deps)
    python3 build/dagu-wifi/Ath12kWifi/tools/fetch-sources.py

    # compile the archive
    scripts/dagu/build-dagu-ath11k-wifi.py

    # re-verify an archive a previous run left behind (no compiler)
    scripts/dagu/build-dagu-ath11k-wifi.py --verify-only

Nothing here writes outside build/dagu-wifi. The archive is a build input for
scripts/dagu/userland/dagu-wifi-userland.py, which packages the userland overlay.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]              # UniXNU-dagu
ADAPTER_DIR = REPO / 'package/drivers/Wifi/ath11k'              # dagu ath11k adapters (this repo)
BUILD = REPO / 'build/dagu-wifi'
DEFAULT_WORKSPACE = BUILD / 'Ath12kWifi'
DEFAULT_OUT = BUILD / 'libDaguAth11kWifi.a'
REPORT = BUILD / 'ath11k-build.json'
ABI_HEADERS = ('nw_abi.h', 'nw_control.h', 'nw_control_endpoint.h')

# The published control surface. Everything else the archive defines is renamed to `_nwk<name>` so
# the driver cannot collide with the board's own globals (and the board cannot accidentally call
# into an internal Linux symbol).
KEEP_SYMBOLS = {
    '_nw_wifi_start', '_nw_wifi_step', '_nw_wifi_stop', '_nw_wifi_stats', '_nw_wifi_set_events',
    '_nw_wifi_scan', '_nw_wifi_scan_frequencies', '_nw_wifi_bss_count', '_nw_wifi_bss_get',
    '_nw_wifi_connect', '_nw_wifi_disconnect', '_nw_wifi_tx', '_nw_wifi_status_get',
    '_nw_wifi_where', '_nw_wifi_power', '_nw_wifi_tx_packet', '_nw_wifi_link_state',
    '_nw_wifi_tx_reasons', '_nw_wifi_buffer_stats_get', '_nw_wifi_buffer_pool_configure',
    '_nw_wifi_buffer_pool_trim', '_nw_wifi_irq_mode', '_nw_wifi_irq_pending',
    '_nw_wifi_wait_ms', '_nw_wifi_poll', '_nw_wifi_set_platform',
    '_nw_wifi_control_transport_set', '_nw_wifi_control_attach', '_nw_wifi_control_detach',
    '_nw_wifi_control_receive', '_nw_wifi_control_writable', '_nw_wifi_control_stats_get',
}

# Headers the ath11k sources expect but that the workspace shim does not carry (they only use
# symbols that do not exist on this target).
STUB_HEADERS = {
    'linux/suspend.h': '#ifndef LX_SUSPEND_H\n#define LX_SUSPEND_H\ntypedef int suspend_state_t;\n#define PM_SUSPEND_ON 0\n#endif\n',
    'linux/msi.h': '#ifndef LX_MSI_H\n#define LX_MSI_H\n#endif\n',
    'linux/of_device.h': '#ifndef LX_OF_DEVICE_H\n#define LX_OF_DEVICE_H\n#endif\n',
    'linux/of_platform.h': '#ifndef LX_OF_PLATFORM_H\n#define LX_OF_PLATFORM_H\n#endif\n',
    'linux/of_irq.h': '#ifndef LX_OF_IRQ_H\n#define LX_OF_IRQ_H\n#endif\n',
    'linux/pm_runtime.h': '#ifndef LX_PM_RUNTIME_H\n#define LX_PM_RUNTIME_H\n#endif\n',
    'linux/reset.h': '#ifndef LX_RESET_H\n#define LX_RESET_H\n#endif\n',
    'linux/regulator/consumer.h': '#ifndef LX_REGULATOR_CONSUMER_H\n#define LX_REGULATOR_CONSUMER_H\n#endif\n',
}

# The ath11k QCA6390 QMI firmware names the driver asks `lx_plat->fw_get` for. Recorded in the
# report so the board side (package/drivers/Wifi/DaguWifiStack.cpp) can map its embedded blobs onto them.
FW_NAMES = ('amss.bin', 'm3.bin', 'board.bin', 'wlan_mac.bin')


def die(message: str) -> 'None':
    raise SystemExit('build-dagu-ath11k-wifi: ' + message)


def rel(path) -> str:
    try:
        return str(Path(path).resolve().relative_to(REPO))
    except ValueError:
        return str(path)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def find_bin(name: str) -> str:
    candidates = (name, f'{name}-24', f'{name}-19', f'{name}-18')
    dirs = [Path('/opt/unixnu-linux/llvm/bin'),
            Path('/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin'),
            Path('/opt/local/libexec/llvm-20/bin'), Path('/opt/homebrew/opt/llvm/bin'), Path('/usr/bin')]
    for directory in dirs:
        for candidate in candidates:
            path = directory / candidate
            if path.is_file():
                return str(path)
    found = shutil.which(name)
    if found:
        return found
    die(f'missing required LLVM tool: {name}')


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, **kwargs)
    if result.returncode:
        die('command failed (%d): %s\n%s%s' % (result.returncode, ' '.join(str(p) for p in command),
                                               result.stdout or '', result.stderr or ''))
    return result


def write_if_changed(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)


def prepare_ath11k_tree(work: Path) -> None:
    """Overlay the dagu ath11k adapters and stage every generated tree (same order as prepare.sh)."""
    linux_ath11k = work / 'deps/linux/drivers/net/wireless/ath/ath11k'
    if not linux_ath11k.is_dir():
        die(f'missing Linux ath11k sources: {rel(linux_ath11k)} (run tools/fetch-sources.py first)')
    for name in ('lx_ath11k_shims.h', 'nw_wifi_ath11k.c', 'nw_debug_ath11k.c', 'sources-ath11k.txt'):
        if not (ADAPTER_DIR / name).is_file():
            die(f'missing adapter {rel(ADAPTER_DIR / name)}')

    for name in STUB_HEADERS:
        write_if_changed(work / 'shim/include' / name, STUB_HEADERS[name].encode())
    shutil.copyfile(ADAPTER_DIR / 'lx_ath11k_shims.h', work / 'shim/include/lx_ath11k_shims.h')
    shutil.copyfile(ADAPTER_DIR / 'nw_wifi_ath11k.c', work / 'src/nw_wifi_ath11k.c')
    shutil.copyfile(ADAPTER_DIR / 'nw_debug_ath11k.c', work / 'src/nw_debug_ath11k.c')
    shutil.copyfile(ADAPTER_DIR / 'sources-ath11k.txt', work / 'tools/sources-ath11k.txt')

    # PCI: the ath11k shims (kernel_ulong_t, swab32, DMI, of_*, resource_size, devm_ioremap...).
    lx_pci = work / 'shim/include/lx_pci.h'
    text = lx_pci.read_text(encoding='utf-8')
    if 'lx_ath11k_shims.h' not in text:
        if '#include <linux/bitmap.h>' not in text:
            die('lx_pci.h lost its <linux/bitmap.h> include anchor')
        text = text.replace('#include <linux/bitmap.h>',
                            '#include <linux/bitmap.h>\n#include "lx_ath11k_shims.h"', 1)
        lx_pci.write_text(text, encoding='utf-8')

    # Direct cfg80211 scan fallback when no userspace wpa_supplicant owns org.unixnu.wifi.control yet.
    ctrl_h = work / 'src/nw_cfg80211_control.h'
    header = ctrl_h.read_text(encoding='utf-8')
    if 'nw_cfg80211_direct_scan' not in header:
        anchor = 'int nw_cfg80211_set_power(int enabled);'
        if header.count(anchor) != 1:
            die('nw_cfg80211_control.h lost its set_power anchor')
        header = header.replace(
            anchor,
            anchor + '\n'
            'int nw_cfg80211_direct_scan(const u8 *ssid, size_t ssid_len, const u32 *freqs, unsigned freq_count);',
            1,
        )
        ctrl_h.write_text(header, encoding='utf-8')

    ctrl_c = work / 'src/nw_cfg80211_control.c'
    control = ctrl_c.read_text(encoding='utf-8')
    if 'nw_cfg80211_direct_scan' not in control:
        control += (
            '\nint nw_cfg80211_direct_scan(const u8 *ssid, size_t ssid_len, const u32 *freqs, unsigned freq_count) {\n'
            '  if (owner) return -EBUSY;\n'
            '  if (!primary || !primary->registered) return -ENODEV;\n'
            '  if (!radio_enabled) return -ERFKILL;\n'
            '  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n'
            '  u8 buf[384]; struct nw_control_builder b;\n'
            '  if (nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST, NW_CONTROL_SCAN, 1, 0, generation, 0)) return -EINVAL;\n'
            '  u8 ssid_entry[33]; memset(ssid_entry, 0, sizeof(ssid_entry));\n'
            '  if (ssid && ssid_len > 0 && ssid_len <= 32) { ssid_entry[0] = (u8)ssid_len; memcpy(ssid_entry + 1, ssid, ssid_len); }\n'
            '  if (nw_control_put(&b, NW_CONTROL_ATTR_SCAN_SSIDS, ssid_entry, sizeof(ssid_entry))) return -EINVAL;\n'
            '  if (freqs && freq_count > 0 && freq_count <= 32) {\n'
            '    u8 fbytes[32 * 4];\n'
            '    for (unsigned i = 0; i < freq_count; i++) put_unaligned_le32(freqs[i], fbytes + i * 4);\n'
            '    if (nw_control_put(&b, NW_CONTROL_ATTR_SCAN_FREQUENCIES, fbytes, freq_count * 4u)) return -EINVAL;\n'
            '  }\n'
            '  struct nw_control_view view;\n'
            '  if (nw_control_decode(b.bytes, b.length, &view)) return -EINVAL;\n'
            '  rtnl_lock();\n'
            '  int err = dev_open(primary, NULL);\n'
            '  if (!err) { wiphy_lock(&rdev->wiphy); err = scan(rdev, &view); wiphy_unlock(&rdev->wiphy); }\n'
            '  rtnl_unlock();\n'
            '  return err;\n'
            '}\n'
        )
        ctrl_c.write_text(control, encoding='utf-8')

    mainline_c = work / 'src/nw_mainline.c'
    mainline = mainline_c.read_text(encoding='utf-8')
    if 'nw_cfg80211_direct_scan' not in mainline:
        anchor = '    if (!result) result = nw_cfg80211_event_send(&b);\n'
        if mainline.count(anchor) != 1:
            die('nw_mainline.c lost its single event_send anchor')
        mainline = mainline.replace(
            anchor,
            anchor
            + '    if (result == NW_CONTROL_NOT_READY && pending.operation == NW_CONTROL_SCAN_REQUEST) {\n'
            + '      int dr = nw_cfg80211_direct_scan(pending.ssid_length ? pending.ssid : NULL, pending.ssid_length,\n'
            + '                                       pending.scan_frequency_count ? pending.scan_frequencies : NULL, pending.scan_frequency_count);\n'
            + '      if (!dr) result = 0;\n'
            + '    }\n',
            1,
        )
        mainline_c.write_text(mainline, encoding='utf-8')

    # Generated header trees (out/pinned), then the MHI tree with its pre-load hook.
    run(['bash', 'tools/pin-headers.sh'], cwd=work)
    mhi_src = work / 'deps/linux/drivers/bus/mhi/host'
    mhi_out = work / 'out/mhi-src'
    if mhi_out.exists():
        shutil.rmtree(mhi_out)
    mhi_out.mkdir(parents=True)
    for source in (*mhi_src.glob('*.c'), mhi_src / 'internal.h'):
        (mhi_out / source.name).symlink_to(source)
    shutil.copyfile(work / 'shim/mhi/trace.h', mhi_out / 'trace.h')
    (mhi_out / 'boot.c').unlink()
    boot = (mhi_src / 'boot.c').read_text(encoding='utf-8')
    mark = '\tret = request_firmware(&firmware, fw_name, dev);'
    if boot.count(mark) != 1:
        die('MHI boot.c lost its request_firmware anchor')
    boot = boot.replace(mark, '\t{ extern void nw_mhi_pre_load(struct mhi_controller *); nw_mhi_pre_load(mhi_cntrl); }\n' + mark, 1)
    write_if_changed(mhi_out / 'boot.c', boot.encode())

    for name, target in (('common.h', work / 'deps/linux/drivers/bus/mhi/common.h'),
                         ('spectral_common.h', work / 'deps/linux/drivers/net/wireless/ath/spectral_common.h')):
        link = work / 'out' / name
        if link.is_symlink() or link.exists():
            link.unlink()
        if not target.is_file():
            die(f'missing generated header source {rel(target)}')
        link.symlink_to(target)

    for command in (['python3', 'tools/apply-os-patches.py'],
                    ['python3', 'tools/prepare-mac80211.py'],
                    ['python3', 'tools/prepare-mac80211.py', '--subsystem', 'cfg80211'],
                    ['python3', 'tools/prepare-crypto.py'],
                    ['python3', 'tools/prepare-cfg80211-native.py'],
                    ['python3', 'tools/prepare-cfg80211-events.py']):
        run(command, cwd=work)

    # ath11k source tree: symlinks plus the three generated copies this board needs.
    ath_out = work / 'out/ath11k-src'
    if ath_out.exists():
        shutil.rmtree(ath_out)
    ath_out.mkdir(parents=True)
    for source in (*linux_ath11k.glob('*.c'), *linux_ath11k.glob('*.h')):
        (ath_out / source.name).symlink_to(source)

    traces = sorted(set(re.findall(r'trace_ath11k_[a-z_0-9]+', '\n'.join(
        path.read_text(encoding='utf-8', errors='ignore')
        for path in (*linux_ath11k.glob('*.c'), *linux_ath11k.glob('*.h'))))))
    (ath_out / 'trace.h').unlink()
    write_if_changed(ath_out / 'trace.h', (
        '#ifndef LX_ATH11K_TRACE_H\n#define LX_ATH11K_TRACE_H\n'
        + ''.join(f'#define {trace}(...) ((void)0)\n' for trace in traces)
        + '#define trace_ath11k_log_dbg_enabled() 0\n#endif\n').encode())

    # Keep the stock DP_RXDMA_*_RING_SIZE values: QCA6390 has one rx_mac_buf_ring per radio MAC
    # (5 GHz + 2.4 GHz), and shrinking the refill ring below stock starves the 2.4 GHz MAC of DP RX
    # buffers, so 2.4 GHz associations never receive EAPOL M1.

    # dp_rx.c: mac80211 accepts vendor VHT MCS 10/11; retain their NSS/BW instead of dropping them.
    (ath_out / 'dp_rx.c').unlink()
    dp_rx = (linux_ath11k / 'dp_rx.c').read_text(encoding='utf-8')
    vht_mark = '\t\tif (rate_mcs > ATH11K_VHT_MCS_MAX) {\n'
    if dp_rx.count(vht_mark) != 1:
        die('ath11k dp_rx.c lost its VHT MCS anchor')
    dp_rx = dp_rx.replace(
        vht_mark,
        '\t\t/* mac80211 accepts vendor VHT MCS 10/11; retain their NSS/BW. */\n'
        '\t\tif (rate_mcs > 11) {\n',
        1,
    )
    write_if_changed(ath_out / 'dp_rx.c', dp_rx.encode())

    # wmi.c: the command-send wait must evaluate its condition once per round (single executor).
    (ath_out / 'wmi.c').unlink()
    wmi = (linux_ath11k / 'wmi.c').read_text(encoding='utf-8')
    patched, count = re.subn(
        r'(^int ath11k_wmi_cmd_send\([\s\S]*?^\})',
        lambda match: match.group(1).replace('wait_event_timeout(', 'wait_event_timeout_once('),
        wmi,
        count=1,
        flags=re.MULTILINE,
    )
    if not count or 'wait_event_timeout_once' not in patched:
        die('ath11k wmi.c lost ath11k_wmi_cmd_send')
    write_if_changed(ath_out / 'wmi.c', patched.encode())

    # pci.c: the init/exit pair is called by nw_wifi_ath11k.c, so it cannot stay static.
    (ath_out / 'pci.c').unlink()
    pci = (linux_ath11k / 'pci.c').read_text(encoding='utf-8')
    for old, new in (('static int ath11k_pci_init(void)', 'int ath11k_pci_init(void)'),
                     ('static void ath11k_pci_exit(void)', 'void ath11k_pci_exit(void)')):
        if pci.count(old) != 1:
            die(f'ath11k pci.c lost the anchor {old!r}')
        pci = pci.replace(old, new, 1)
    write_if_changed(ath_out / 'pci.c', pci.encode())

    # mac.c: board MAC for an invalid/00:03:7f address, and the mgmt-tx flush that keeps
    # disconnect from burning three 5-second ATH11K_FLUSH_TIMEOUTs in the single-executor shim.
    (ath_out / 'mac.c').unlink()
    mac = (linux_ath11k / 'mac.c').read_text(encoding='utf-8')
    addr_mark = '\tSET_IEEE80211_PERM_ADDR(ar->hw, ar->mac_addr);\n'
    if mac.count(addr_mark) != 1:
        die('ath11k mac.c lost its SET_IEEE80211_PERM_ADDR anchor')
    if mac.count('#include "mac.h"\n') != 1:
        die('ath11k mac.c lost its mac.h include anchor')
    mac = mac.replace('#include "mac.h"\n', '#include "mac.h"\nvoid nw_board_mac(u8 *a);\n', 1)
    mac = mac.replace(
        addr_mark,
        '\tif (!is_valid_ether_addr(ar->mac_addr) || (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n'
        '\t\tnw_board_mac(ar->mac_addr);\n\t}\n' + addr_mark,
        1,
    )
    flush_mark = (
        'static void ath11k_mac_op_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,\n'
        '\t\t\t\tu32 queues, bool drop)\n'
        '{\n'
        '\tstruct ath11k *ar = hw->priv;\n'
        '\n'
        '\tif (drop)\n'
        '\t\treturn;\n'
        '\n'
        '\tath11k_mac_flush_tx_complete(ar);\n'
        '}\n'
    )
    if mac.count(flush_mark) != 1:
        die('ath11k mac.c lost its ath11k_mac_op_flush anchor')
    mac = mac.replace(
        flush_mark,
        'static void ath11k_mac_op_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,\n'
        '\t\t\t\tu32 queues, bool drop)\n'
        '{\n'
        '\tstruct ath11k *ar = hw->priv;\n'
        '\n'
        '\tif (drop)\n'
        '\t\treturn;\n'
        '\n'
        '\tif (!mutex_is_locked(&ar->conf_mutex))\n'
        '\t\tflush_work(&ar->wmi_mgmt_tx_work);\n'
        '\tath11k_mac_flush_tx_complete(ar);\n'
        '}\n',
        1,
    )
    write_if_changed(ath_out / 'mac.c', mac.encode())


def compile_flags(work: Path, target: str, resource: str) -> list[str]:
    return [
        '-target', target, '-mkernel', '-O2', '-g0',
        '-ffreestanding', '-fno-builtin', '-fno-common', '-fno-strict-aliasing', '-fwrapv',
        '-fno-stack-protector', '-Wno-incompatible-pointer-types', '-Wno-error',
        '-Wno-incompatible-sysroot',
        '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-momit-leaf-frame-pointer',
        '-std=gnu11', '-w',
        '-DCONFIG_ATH11K_DEBUG', '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
        '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""',
        '-nostdinc', '-isystem', str(work / 'shim/libc'), '-isystem', resource,
        '-include', 'lx_pci.h',
        '-I', str(work / 'shim/include'), '-I', str(work / 'include'),
        '-I', str(work / 'out/pinned'), '-I', str(work / 'src'), '-I', str(work / 'out'),
    ]


def source_jobs(work: Path) -> list[tuple[Path, str, list[str]]]:
    """(source, object basename, extra include flags) for every line of sources-ath11k.txt."""
    tree_flags = {
        'ath11k': ['-I', str(work / 'out/ath11k-src')],
        'mhi': ['-I', str(work / 'out/mhi-src')],
        'qmi': ['-I', str(work / 'out/os-src')],
        'mac80211': ['-I', str(work / 'out/mac80211')],
        'cfg80211': ['-I', str(work / 'out/cfg80211')],
        'generated': ['-I', str(work / 'out/cfg80211')],
        'crypto': ['-I', str(work / 'shim/crypto'), '-I', str(work / 'out/crypto')],
    }
    jobs: list[tuple[Path, str, list[str]]] = []
    for line in (work / 'tools/sources-ath11k.txt').read_text(encoding='utf-8').splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        tree, _, name = line.partition(':') if ':' in line else ('', '', line)
        if tree in ('ath11k', 'mhi'):
            source = work / 'out' / f'{tree}-src' / name
        elif tree == 'qmi':
            # apply-os-patches.py stages the QMI files under out/os-src (qmi_encdec.c is a symlink).
            source = work / 'out/os-src' / name
        elif tree in ('mac80211', 'cfg80211', 'crypto'):
            source = work / 'out' / tree / name
        elif tree == 'generated':
            source = work / 'out' / name
        else:
            source = work / name
        extra = tree_flags.get(tree, tree_flags['ath11k'] if name.startswith('src/') else [])
        if name.startswith('src/nw_cfg80211_'):
            extra = tree_flags['cfg80211']
        if name == 'src/nw_fils.c':
            extra = tree_flags['mac80211']
        if name == 'src/nw_crypto_mac80211.c':
            extra = tree_flags['crypto'] + tree_flags['mac80211']
        if tree == 'crypto' and name == 'aes-siv.c':
            extra = [*extra, '-Daes_siv_encrypt=nw_aes_siv_encrypt',
                     '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((source, (tree + '_' if tree else '') + Path(name).stem + '.o', extra))
    if not jobs:
        die('tools/sources-ath11k.txt is empty')
    return jobs


def build_archive(work: Path, out_archive: Path, target: str, jobs_count: int) -> dict:
    clang = find_bin('clang')
    llvm_nm = find_bin('llvm-nm')
    llvm_objcopy = find_bin('llvm-objcopy')
    llvm_ar = find_bin('llvm-ar')
    resource = run([clang, '-print-resource-dir']).stdout.strip() + '/include'
    flags = compile_flags(work, target, resource)

    out = out_archive.parent
    raw = out / 'raw'
    out.mkdir(parents=True, exist_ok=True)
    if raw.exists():
        shutil.rmtree(raw)
    raw.mkdir(parents=True, exist_ok=True)

    source_jobs_list = source_jobs(work)
    missing = [str(source) for source, _obj, _extra in source_jobs_list if not source.is_file()]
    if missing:
        die('missing sources (%d): %s' % (len(missing), ', '.join(rel(path) for path in missing[:8])))

    def compile_one(job):
        source, object_name, extra = job
        raw_object = raw / object_name
        result = subprocess.run([clang, '-c', *extra, *flags, str(source), '-o', str(raw_object)],
                                capture_output=True, text=True)
        return raw_object, (None if result.returncode == 0 else result.stderr)

    with ThreadPoolExecutor(max_workers=jobs_count) as pool:
        results = list(pool.map(compile_one, source_jobs_list))

    errors = [(source, err) for (source, _obj, _extra), (_raw, err) in zip(source_jobs_list, results) if err]
    if errors:
        for source, err in errors[:6]:
            sys.stderr.write(f'=== {rel(source)} ===\n{err[:2000]}\n')
        die(f'ath11k compile failed ({len(errors)}/{len(source_jobs_list)} objects)')

    defined: set[str] = set()
    for raw_object, _err in results:
        listing = run([llvm_nm, '-g', '--defined-only', str(raw_object)]).stdout
        for line in listing.splitlines():
            parts = line.split()
            if len(parts) == 3:
                defined.add(parts[2])

    mapping = out / 'rename.txt'
    mapping.write_text(''.join(f'{name} _nwk{name}\n' for name in sorted(defined - KEEP_SYMBOLS)),
                       encoding='utf-8')
    objects = [raw / object_name for _source, object_name, _extra in source_jobs_list]
    renamed = []
    for object_path in objects:
        final = out / object_path.name
        shutil.copyfile(object_path, final)
        if mapping.stat().st_size:
            run([llvm_objcopy, f'--redefine-syms={mapping}', str(final)])
        renamed.append(final)

    out_archive.unlink(missing_ok=True)
    run([llvm_ar, 'rcs', str(out_archive), *[str(object_path) for object_path in renamed]])
    return {'objects': len(renamed), 'bytes': out_archive.stat().st_size,
            'defined_before_rename': len(defined), 'renamed': len(defined - KEEP_SYMBOLS)}


def verify_archive(archive: Path, work: Path | None = None) -> dict:
    """Re-derive every claim about the archive from the archive itself."""
    if not archive.is_file():
        die(f'missing archive {rel(archive)}; run the script without --verify-only first')
    llvm_nm = find_bin('llvm-nm')
    llvm_ar = find_bin('llvm-ar')
    llvm_objdump = find_bin('llvm-objdump')
    lipo = find_bin('lipo')

    members = [line.strip() for line in run([llvm_ar, 't', str(archive)]).stdout.splitlines() if line.strip()]
    if not members:
        die(f'{rel(archive)} has no members')
    defined = set()
    for line in run([llvm_nm, '-g', '--defined-only', str(archive)]).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            defined.add(parts[2])
    missing = sorted(KEEP_SYMBOLS - defined)
    if missing:
        die(f'{rel(archive)} is missing control symbols: {", ".join(missing)}')
    leaked = sorted(name for name in defined - KEEP_SYMBOLS if not name.startswith('_nwk'))
    if leaked:
        die(f'{rel(archive)} exports non-namespaced symbols: {", ".join(leaked[:8])}')

    arch = run([lipo, '-info', str(archive)]).stdout.strip()
    if 'arm64' not in arch:
        die(f'{rel(archive)}: lipo reports no arm64 architecture: {arch}')

    # No object may contribute a constructor: a __mod_init_func section would run at kernel link
    # time and call ath11k init from an archive the kernel only pulls symbols from on demand.
    scratch = archive.parent / 'verify-objects'
    if scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True)
    extraction = subprocess.run([llvm_ar, 'x', str(archive)], cwd=scratch, capture_output=True, text=True)
    if extraction.returncode:
        die(f'llvm-ar x failed: {extraction.stderr}')
    constructors = []
    for member in sorted(scratch.iterdir()):
        headers = run([llvm_objdump, '--macho', '--section-headers', str(member)]).stdout
        if '__mod_init_func' in headers or '__init_offsets' in headers:
            constructors.append(member.name)
    shutil.rmtree(scratch)
    if constructors:
        die(f'{rel(archive)} carries constructors in: {", ".join(constructors[:8])}')

    signal_objects = [name for name in members if name.startswith('ath11k_')]
    nw_objects = [name for name in members if name.startswith('src_nw_') or name.startswith('nw_')]
    return {
        'path': rel(archive), 'bytes': archive.stat().st_size, 'sha256': sha256(archive.read_bytes()),
        'objects': len(members), 'ath11k_objects': len(signal_objects),
        'control_symbols': sorted(KEEP_SYMBOLS & defined), 'arch': arch,
        'constructors': constructors, 'namespaced_prefix': '_nwk',
        'fw_names': list(FW_NAMES), 'nw_objects': len(nw_objects),
    }


def export_abi_headers(work: Path) -> dict:
    """Publish the board-facing ABI headers next to the archive, byte for byte."""
    exported = {}
    include = BUILD / 'include'
    for name in ABI_HEADERS:
        source = work / 'include' / name
        if not source.is_file():
            die(f'missing workspace ABI header {rel(source)}')
        data = source.read_bytes()
        write_if_changed(include / name, data)
        exported[name] = sha256(data)
    return exported


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--workspace', type=Path, default=DEFAULT_WORKSPACE,
                        help='Ath12kWifi checkout with fetched deps/ (default: %s)' % rel(DEFAULT_WORKSPACE))
    parser.add_argument('--out', type=Path, default=DEFAULT_OUT,
                        help='output archive (default: %s)' % rel(DEFAULT_OUT))
    parser.add_argument('--target', default='arm64-apple-ios17.0')
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--verify-only', action='store_true',
                        help='re-verify --out without compiling')
    args = parser.parse_args()
    work = args.workspace.resolve()
    archive = args.out.resolve()

    if not work.is_dir():
        die(f'missing workspace {work} (git clone https://github.com/UniXNU/Ath12kWifi.git)')

    abi = export_abi_headers(work) if (work / 'include').is_dir() else {}
    report = {'target': args.target, 'workspace': rel(work), 'abi_headers': abi,
              'adapters': {name: sha256((ADAPTER_DIR / name).read_bytes())
                           for name in ('lx_ath11k_shims.h', 'nw_wifi_ath11k.c',
                                        'nw_debug_ath11k.c', 'sources-ath11k.txt',
                                        'ath11k-flush-mgmt-tx-work.patch')}}
    if not args.verify_only:
        if not (work / 'deps/linux/drivers/net/wireless/ath/ath11k').is_dir():
            die('missing deps/linux ath11k sources; run tools/fetch-sources.py in the workspace first')
        prepare_ath11k_tree(work)
        report['build'] = build_archive(work, archive, args.target, args.jobs)
    report['archive'] = verify_archive(archive, work)
    REPORT.parent.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')

    print(f'archive  {report["archive"]["path"]} ({report["archive"]["bytes"]} B)')
    print(f'sha256   {report["archive"]["sha256"]}')
    print(f'objects  {report["archive"]["objects"]} ({report["archive"]["ath11k_objects"]} ath11k)')
    print(f'arch     {report["archive"]["arch"]}')
    print(f'symbols  {len(report["archive"]["control_symbols"])}/{len(KEEP_SYMBOLS)} control '
          f'symbols exported, internals renamed {report["archive"]["namespaced_prefix"]}*')
    print('ctors    none (no __mod_init_func / __init_offsets)')
    print(f'abi      {", ".join(f"{name} {digest[:12]}" for name, digest in abi.items()) or "none"}')
    print(f'report   {rel(REPORT)}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
