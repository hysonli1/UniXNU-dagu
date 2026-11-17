#!/usr/bin/env python3
"""BootLog 一步取日志+解码。

前提：设备已手动进入 bootloader 模式（电源键+音量下）。
用法：python3 pull-bootlog.py [--out bootlog] [--twrp path/to/twrp.img]

流程：fastboot boot TWRP → adb dd 提取 → adb pull → read-sheng-log.py 解码。
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

ADB = r'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'
FASTBOOT = r'C:\env\platform-tools_r37.0.1-win\platform-tools\fastboot.exe'
TWRP = r'D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3\tools\twrp\RE0479boot\boot.img'
DECODER = r'D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3\mirror\refs\UniXNU-sheng\scripts\read-sheng-log.py'
BIN = 'bootlog.bin'


def run(cmd, **kw):
    print(f'  $ {" ".join(str(c) for c in cmd)}')
    return subprocess.run(cmd, **kw)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', default='bootlog', help='output directory')
    ap.add_argument('--twrp', default=TWRP, help='TWRP boot.img path')
    ap.add_argument('--decoder', default=DECODER, help='read-sheng-log.py path')
    ap.add_argument('--no-reboot', action='store_true', help='skip fastboot boot (device already in TWRP)')
    args = ap.parse_args()

    print('=== BootLog 一键取日志 ===')

    # 1. Boot TWRP
    if not args.no_reboot:
        print('[1/5] 启动 TWRP...')
        r = run([FASTBOOT, 'boot', args.twrp])
        if r.returncode != 0:
            print('fastboot boot 失败，请确认设备在 bootloader 模式')
            sys.exit(1)

    # 2. Wait for ADB (poll with timeout, reset server if needed)
    print('[2/5] 等待 ADB 连接...')
    # Reset ADB server first (stale state can block detection)
    subprocess.run([ADB, 'kill-server'], capture_output=True, timeout=10)
    time.sleep(1)
    subprocess.run([ADB, 'start-server'], capture_output=True, timeout=10)
    deadline = time.time() + 120  # max 2 minutes
    connected = False
    while time.time() < deadline:
        try:
            r = subprocess.run([ADB, 'shell', 'echo', 'alive'], capture_output=True, text=True, timeout=10)
            if 'alive' in r.stdout:
                connected = True
                break
        except subprocess.TimeoutExpired:
            pass
        # Show what adb sees (for debugging)
        dr = subprocess.run([ADB, 'devices'], capture_output=True, text=True, timeout=10)
        print(f'  adb devices: {dr.stdout.strip().replace(chr(10), " | ")}')
        time.sleep(5)
    if not connected:
        print('ADB 等待超时（120秒），请检查 TWRP 是否已启动并开启 USB 调试')
        sys.exit(1)
    print('  ADB 已连接')
    time.sleep(2)

    # 3. Extract log (tail 32 MiB)
    print('[3/5] 从 UFS 提取日志...')
    run([ADB, 'shell', 'dd if=/dev/block/by-name/unixnu bs=4096 skip=12574720 count=8192 of=/tmp/bootlog.bin'])

    # 4. Pull to host
    print('[4/5] 拉取日志文件...')
    run([ADB, 'pull', f'/tmp/{BIN}', BIN])
    if not Path(BIN).exists():
        print(f'{BIN} 拉取失败')
        sys.exit(1)

    # 5. Decode
    print('[5/5] 解码日志...')
    out = Path(args.out)
    if out.exists():
        import shutil
        shutil.rmtree(out)
    run([sys.executable, args.decoder, '--decode', BIN, '--out', str(out)])

    # Show results
    if out.exists():
        dirs = [d for d in out.iterdir() if d.is_dir()]
        if dirs:
            log_dir = dirs[0]
            print(f'\n=== 解码完成 ===')
            print(f'日志目录: {log_dir}')
            header = log_dir / 'header.txt'
            if header.exists():
                print(f'\n--- header ---')
                print(header.read_text())
            msgbuf = log_dir / 'msgbuf.txt'
            if msgbuf.exists():
                lines = msgbuf.read_text().splitlines()
                print(f'msgbuf.txt: {len(lines)} 行')
                print(f'--- 最后 10 行 ---')
                for line in lines[-10:]:
                    print(line)

    print('\n=== 完成 ===')


if __name__ == '__main__':
    main()
