#!/bin/bash
# build-all.sh — dagu 一键编译脚本
#
# 所有配置从 UniXNU-dagu/ 私有仓库读取，不修改 UniXNU/ 官方仓库。
# 用法:
#   ./scripts/build-all.sh              # 全量编译（kernel + package + firmware + payload + bootimg）
#   ./scripts/build-all.sh kernel       # 只编译内核
#   ./scripts/build-all.sh payload      # 只编译 payload
#   ./scripts/build-all.sh bootimg      # 只编译 boot 镜像
#   ./scripts/build-all.sh userdata     # 编译 userdata（体积大，显式执行）
#   ./scripts/build-all.sh all          # 全量 + userdata
set -euo pipefail

# === 路径配置（全部相对于本脚本位置）===
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DEV_ROOT="$(dirname "$SCRIPT_DIR")"           # UniXNU-dagu/
PROJECT_ROOT="$(dirname "$DEV_ROOT")"         # uinxnu-dagu-3/
UX_ROOT="$PROJECT_ROOT/UniXNU"               # UniXNU/（官方，不动）
UEFI_ROOT="$PROJECT_ROOT/uefi-dagu"          # uefi-dagu/

# === 环境变量（不写 unixnu.local.toml，不碰 UniXNU/）===
export UNIXNU_OUT="$DEV_ROOT/out"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"

# === 构建参数 ===
CHIP_ID="${CHIP_ID:-ac6ddcb54ddd360b}"
TARGET="${TARGET:-RELEASE}"
DTB="$UEFI_ROOT/Resources/DTBs/dagu.dtb"
OUT="$UNIXNU_OUT/dagu/ipados-17.7.11-21H461/dagu"
# Inputs the kernel link and the XNU source prep otherwise expect from the shell.
export XNU_VERIFIED_ROOT_ARCHIVE="${XNU_VERIFIED_ROOT_ARCHIVE:-$OUT/tree/build/verified-root-os-xnu-bundle/libVerifiedRootProbe.a}"
export SSL_CERT_FILE="${SSL_CERT_FILE:-/etc/ssl/cert.pem}"

# === 依赖检查 ===
check_deps() {
    local missing=0
    for cmd in python3 xcrun git make; do
        command -v "$cmd" >/dev/null || { echo "ERROR: $cmd not found"; missing=1; }
    done
    [ "$missing" = 0 ] || exit 1
    [ -d "$UX_ROOT" ] || { echo "ERROR: UniXNU/ not found at $UX_ROOT"; exit 1; }
    [ -d "$UEFI_ROOT" ] || { echo "ERROR: uefi-dagu/ not found at $UEFI_ROOT"; exit 1; }
}

# === 单步构建 ===
build_kernel() {
    echo "== ① kernel =="
    # .config is only read by the build, never regenerated. If its inputs changed since
    # it was produced, compiling here would silently use the old CONFIG_* set.
    python3 "$SCRIPT_DIR/config-freshness.py" --device "$DEV_ROOT" --out "$OUT" || {
        echo "  .config is stale: run scripts/defconfig-dagu.sh, then rebuild" >&2
        exit 1
    }
    cd "$UX_ROOT"
    python3 ./unixnu build kernel -D ../UniXNU-dagu --config "$DEV_ROOT/unixnu.local.toml"
    echo "== kernel provenance =="
    local carrier="$OUT/tree/build/sheng-ufs/libShengUfs.a"
    local kit="$OUT/tree/build/dagu-a650-gmu/libDaguA650Gmu.a"
    for f in "$OUT/kernel/kernel.macho" "$carrier" "$kit"; do
        if [ -f "$f" ]; then
            printf '  %-24s %s  %s\n' "$(basename "$f")" \
                "$(stat -f '%Sm' -t '%H:%M:%S' "$f")" "$(shasum -a 256 "$f" | cut -c1-16)"
        fi
    done
    if [ -f "$carrier" ]; then
        # No pipe here: `grep -q` exits early, llvm-nm dies of SIGPIPE, and `set -o pipefail`
        # then reports the pipeline as failed even though the symbol was found.
        nm_out=$(llvm-nm -g "$carrier" 2>/dev/null || true)
        case "$nm_out" in
            *_A650GmuColdStart*)
                echo "  a650 kit: _A650GmuColdStart present in libShengUfs.a" ;;
            *)
                echo "  WARNING: _A650GmuColdStart is NOT in $carrier - the kernel will not contain the a650 kit" >&2 ;;
        esac
    fi
    echo "== kernel: $OUT/kernel/kernel.macho =="
}

build_package() {
    echo "== ② package =="
    cd "$UX_ROOT"
    python3 ./unixnu build package -D ../UniXNU-dagu --config "$DEV_ROOT/unixnu.local.toml"
}

build_firmware() {
    echo "== ③ firmware =="
    cd "$UX_ROOT"
    python3 ./unixnu build firmware -D ../UniXNU-dagu --config "$DEV_ROOT/unixnu.local.toml" --uefi ../uefi-dagu --target "$TARGET"
    echo "== firmware: $UEFI_ROOT/Build/daguPkg/${TARGET}_CLANGPDB/FV/SILICIUM_UEFI.fd =="
}

build_userdata() {
    echo "== ④ userdata =="
    # The sparse image is what fastboot can stream; build-userdata.sh is the only step
    # that packs it, so delegate whenever an IPSW is available.
    if [ -n "${IPSW:-}" ]; then
        IPSW="$IPSW" DEVICE_DIR="$OUT" OUT="$UNIXNU_OUT" bash "$SCRIPT_DIR/build-userdata.sh"
    else
        echo "== WARNING: IPSW is unset, so no sparse image will be packed =="
        cd "$UX_ROOT"
        python3 ./unixnu build userdata -D ../UniXNU-dagu --config "$DEV_ROOT/unixnu.local.toml"
    fi
    echo "== userdata: $OUT/userdata/userdata-root.img (+ .sparse.img when IPSW is set) =="
}

# payload 与 bootimg 不能分开做。`unixnu build payload` 只写 version/[boot]/[kits]，
# 不写 [ui]（菜单退回 scale 5，第四张卡画不出来），也只有在给了
# --owner-trust-cache 时才把 kernel.macho.trustcache 打进去（缺了 AMFI 会杀掉 pid 1）。
# 所以这两步一律交给 build-boot.sh：它补 [ui]、带上 owner trust cache 与 Data seed，
# 并在最后跑 verify-boot-artifacts.py（缺任何一项就让构建失败。
# 2026-11-20 就是因为跨过了它，payload 里没有信任缓存（trust_cache_sha256=null），
# 真机每次都卡在 "unsuitable CT policy 0"。
build_payload() {
    echo "== ⑤ payload (+ [ui]) =="
    UNIQUE_CHIP_ID="$CHIP_ID" bash "$SCRIPT_DIR/build-boot.sh" --skip-bootimg
    echo "== payload: $OUT/payload/payload.img =="
}

build_bootimg() {
    echo "== ⑥ bootimg =="
    UNIQUE_CHIP_ID="$CHIP_ID" bash "$SCRIPT_DIR/build-boot.sh" --skip-payload
    echo "== bootimg: $OUT/boot/boot.img =="
}

# all/full 用这个：payload + [ui] + bootimg 一次做完，不会漏步。
build_boot_once() {
    echo "== ⑤⑥ payload + [ui] + bootimg =="
    UNIQUE_CHIP_ID="$CHIP_ID" bash "$SCRIPT_DIR/build-boot.sh"
}

# === 哈希校验 ===
verify() {
    echo ""
    echo "== 校验 =="
    shasum -a 256 \
        "$OUT/kernel/kernel.macho" \
        "$OUT/payload/payload.img" \
        "$OUT/boot/boot.img" \
        "$UEFI_ROOT/Build/daguPkg/${TARGET}_CLANGPDB/FV/SILICIUM_UEFI.fd" 2>/dev/null || true
    echo ""
    echo "== 产物清单 =="
    ls -lh "$OUT/kernel/kernel.macho" "$OUT/payload/payload.img" "$OUT/boot/boot.img" 2>/dev/null
    echo ""
    echo "== 产物校验（缺 [ui] / 缺信任缓存就失败）=="
    python3 "$SCRIPT_DIR/verify-boot-artifacts.py" --device-dir "$OUT"
}

# === 主流程 ===
check_deps

case "${1:-all}" in
    kernel)     build_kernel ;;
    package)    build_package ;;
    firmware)   build_firmware ;;
    userdata)   build_userdata ;;
    payload)    build_payload ;;
    bootimg)    build_bootimg ;;
    verify)     verify ;;
    all)
        build_kernel
        build_package
        build_firmware
        build_boot_once
        verify
        ;;
    full)
        build_kernel
        build_package
        build_firmware
        build_userdata
        build_boot_once
        verify
        ;;
    *)
        echo "用法: $0 {kernel|package|firmware|userdata|payload|bootimg|verify|all|full}"
        echo "  all  = kernel + package + firmware + payload + bootimg"
        echo "  full = all + userdata"
        exit 1
        ;;
esac

echo ""
echo "== 完成 =="
