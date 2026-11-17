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
    cd "$UX_ROOT"
    python3 ./unixnu build kernel -D ../UniXNU-dagu
    echo "== kernel: $OUT/kernel/kernel.macho =="
}

build_package() {
    echo "== ② package =="
    cd "$UX_ROOT"
    python3 ./unixnu build package -D ../UniXNU-dagu
}

build_firmware() {
    echo "== ③ firmware =="
    cd "$UX_ROOT"
    python3 ./unixnu build firmware -D ../UniXNU-dagu --uefi ../uefi-dagu --target "$TARGET"
    echo "== firmware: $UEFI_ROOT/Build/daguPkg/${TARGET}_CLANGPDB/FV/SILICIUM_UEFI.fd =="
}

build_userdata() {
    echo "== ④ userdata =="
    cd "$UX_ROOT"
    python3 ./unixnu build userdata -D ../UniXNU-dagu
    echo "== userdata: $OUT/userdata/userdata-root.img =="
}

build_payload() {
    echo "== ⑤ payload =="
    cd "$UX_ROOT"
    python3 ./unixnu build payload -D ../UniXNU-dagu --unique-chip-id "$CHIP_ID"
    echo "== payload: $OUT/payload/payload.img =="
}

build_bootimg() {
    echo "== ⑥ bootimg =="
    cd "$UX_ROOT"
    python3 ./unixnu bootimg -D ../UniXNU-dagu --uefi ../uefi-dagu \
        --dtb "$DTB" --target "$TARGET"
    echo "== bootimg: $OUT/boot/boot.img =="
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
        build_payload
        build_bootimg
        verify
        ;;
    full)
        build_kernel
        build_package
        build_firmware
        build_userdata
        build_payload
        build_bootimg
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
