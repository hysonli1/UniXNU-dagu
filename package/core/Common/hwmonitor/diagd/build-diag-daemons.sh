#!/bin/sh
# package/core/Common/hwmonitor/diagd/build-diag-daemons.sh —— 编译并 4K 签名本单元的两个用户态产物：
#
#   build/dagu-diag/dagu-diagd       org.unixnu.dagu-diagd      dagu-diagd-entitlements.plist
#   build/dagu-diag/dagu-tcrestore   org.unixnu.dagu-tcrestore  dagu-tcrestore-entitlements.plist
#
# 两者使用完全相同的工具链与签名参数（arm64-apple-ios17.0 / -O2 -g0 / --pagesize 4096 /
# --sign - / no-container entitlement），产物由
# package/core/SysHook/hooks/ipados-17.7.11-21H461/diagd.toml 声明：
#   [[files]] wifi-bin/dagu-diagd, wifi-bin/dagu-tcrestore
#   [[launchd.add_jobs]] org.unixnu.dagu-diagd.plist, org.unixnu.dagu-tcrestore.plist
#   [[trust_entries]] dagu-diagd, dagu-tcrestore (category 7)
#
# 用法：sh build-diag-daemons.sh   （在任意目录调用；只写 build/dagu-diag/）
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
REPO=$(cd "$HERE/../../../../.." && pwd -P)
OUT="$REPO/build/dagu-diag"

die() { printf 'build-diag-daemons: %s\n' "$*" >&2; exit 1; }

SDK=$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || true)
[ -n "$SDK" ] && [ -d "$SDK" ] || die "no iphoneos SDK (xcrun --sdk iphoneos --show-sdk-path failed)"
CLANG=$(xcrun -f clang) || die "no clang from xcrun"

mkdir -p "$OUT"

# ---- dagu-diagd：与 scripts/dagu/userland/dagu-diag-userland.py 同一份编译/签名参数 ----
"$CLANG" -target arm64-apple-ios17.0 -isysroot "$SDK" -O2 -g0 \
    -Wno-incompatible-sysroot -Wall -Wextra -Werror -fobjc-arc \
    -o "$OUT/dagu-diagd" "$HERE/diagd_core.c" "$HERE/dagu_diagd.mm" \
    -framework Foundation -framework CoreFoundation -lc++
codesign --force --sign - --pagesize 4096 --identifier org.unixnu.dagu-diagd \
    --entitlements "$HERE/dagu-diagd-entitlements.plist" "$OUT/dagu-diagd"

# ---- dagu-tcrestore：纯 C，同样的 target / 4K signing / no-container entitlement ----
"$CLANG" -target arm64-apple-ios17.0 -isysroot "$SDK" -O2 -g0 \
    -Wno-incompatible-sysroot -Wall -Wextra -Werror \
    -o "$OUT/dagu-tcrestore" "$HERE/dagu_tcrestore.c"
codesign --force --sign - --pagesize 4096 --identifier org.unixnu.dagu-tcrestore \
    --entitlements "$HERE/dagu-tcrestore-entitlements.plist" "$OUT/dagu-tcrestore"

# ---- 逐产物自证：严格签名、Page size=4096、CDHash ----
for bin in dagu-diagd dagu-tcrestore; do
    path="$OUT/$bin"
    codesign --verify --strict "$path" || die "$bin: codesign --verify failed"
    display=$(codesign --display --verbose=4 "$path" 2>&1) || die "$bin: codesign --display failed"
    printf '%s\n' "$display" | grep -q '^Page size=4096$' ||
        die "$bin: Page size is not 4096"
    printf '%s\n' "$display" | grep -q '^Signature=adhoc$' ||
        die "$bin: not ad-hoc signed"
    cdhash=$(printf '%s\n' "$display" | sed -n 's/^CDHash=//p')
    [ -n "$cdhash" ] || die "$bin: no CDHash"
    bytes=$(wc -c <"$path" | tr -d ' ')
    sha=$(shasum -a 256 "$path" | awk '{print $1}')
    printf 'build-diag-daemons: %s %s B, CDHash %s, sha256 %s, Page size=4096\n' \
        "$bin" "$bytes" "$cdhash" "$sha"
done

printf 'build-diag-daemons: ok (%s)\n' "$SDK"
