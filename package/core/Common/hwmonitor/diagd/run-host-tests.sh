#!/bin/sh
# package/core/Common/hwmonitor/diagd/run-host-tests.sh —— dagu-diagd 的 host 侧门禁。
#
# 三件事，全部在 macOS 本机跑通（不需要设备、不需要 iOS 运行时）：
#   1. 用交付旗标（C11 / -Wall -Wextra -Werror）编译 diagd_core.c —— 它就是守护进程里
#      所有文本/JSON/HTTP 逻辑，host 与设备是同一份代码；
#   2. 编译并运行 test_diagd_host.c（HTTP 解析 / query decode / JSON 转义 / TSV→JSON /
#      klog 头 / .ips 路径穿越拦截）；
#   3. 有 iphoneos SDK 时，再用交付旗标对 dagu_diagd.mm 做一次 -fsyntax-only 门禁
#      （socket / sysctl / 崩溃日志 JSON 转义不许有告警）；没有 SDK 就跳过并说明。
#
# 用法：直接执行本脚本（可从任意目录调用）。
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
CC=${CC:-clang}
CFLAGS="-std=c11 -O1 -g -Wall -Wextra -Werror"
OBJCFLAGS="-target arm64-apple-ios17.0 -O2 -g0 -Wall -Wextra -Werror -fobjc-arc -Wno-incompatible-sysroot"
IOSSFLAGS="-target arm64-apple-ios17.0 -O2 -g0 -Wall -Wextra -Werror -Wno-incompatible-sysroot"
OUT=${TMPDIR:-/tmp}/dagu-diagd-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

fail() {
    printf 'run-host-tests: %s\n' "$*" >&2
    exit 1
}

note() {
    printf 'run-host-tests: %s\n' "$*"
}

[ -f "$HERE/diagd_core.c" ] || fail "missing diagd_core.c"
[ -f "$HERE/diagd_core.h" ] || fail "missing diagd_core.h"
[ -f "$HERE/test_diagd_host.c" ] || fail "missing test_diagd_host.c"
[ -f "$HERE/dagu_tcrestore.c" ] || fail "missing dagu_tcrestore.c"
[ -f "$HERE/dagu-tcrestore-entitlements.plist" ] ||
    fail "missing dagu-tcrestore-entitlements.plist"
grep -q 'com.apple.private.security.no-container' \
    "$HERE/dagu-tcrestore-entitlements.plist" ||
    fail "dagu-tcrestore entitlements lack com.apple.private.security.no-container"

note "dir=$HERE"
note "cc=$CC ($CFLAGS)"

# ---------------------------------------------------------------------------
# 1. 核心层：strict 编译
# ---------------------------------------------------------------------------
$CC $CFLAGS -c "$HERE/diagd_core.c" -o "$OUT/diagd_core.o" || fail "compile failed: diagd_core.c"
note "core: diagd_core.c clean (-Wall -Wextra -Werror)"

# ---------------------------------------------------------------------------
# 1a. 开机恢复进程：host 侧 strict 编译（设备侧语法门禁见第 3 节）
# ---------------------------------------------------------------------------
$CC $CFLAGS -c "$HERE/dagu_tcrestore.c" -o "$OUT/dagu_tcrestore.o" ||
    fail "compile failed: dagu_tcrestore.c"
note "core: dagu_tcrestore.c clean (-Wall -Wextra -Werror)"

# ---------------------------------------------------------------------------
# 1b. 出口契约：守护进程只认新名字 kern.hw_mon_*，不保留旧别名
# ---------------------------------------------------------------------------
for oid in hw_mon_list hw_mon_read hw_mon_log hw_mon_write hw_mon_mask; do
    grep -q "kern\.$oid" "$HERE/dagu_diagd.mm" || fail "dagu_diagd.mm never reads kern.$oid"
done
if grep -q 'kern\.dagu_mon' "$HERE/dagu_diagd.mm" "$HERE/diagd_core.c" "$HERE/diagd_core.h"; then
    fail "legacy kern.dagu_mon_* names still present"
fi
note "daemon: uses kern.hw_mon_{list,read,log,write,mask}; no legacy aliases"

# /api/ui/config 路由契约：GET 路由必须在表里，按固定路径读取 128 KiB 上限的 JSON。
grep -q '"/api/ui/config", handle_ui_config, kGet' "$HERE/dagu_diagd.mm" ||
    fail "dagu_diagd.mm is missing the GET /api/ui/config route"
grep -q 'kUiConfigPath = "/private/var/db/dagu/ui-config.json"' "$HERE/dagu_diagd.mm" ||
    fail "dagu_diagd.mm does not read /private/var/db/dagu/ui-config.json"
grep -q 'diagd_read_ui_config(kUiConfigPath, content, DIAGD_UI_CONFIG_MAX, &len)' \
    "$HERE/dagu_diagd.mm" ||
    fail "handle_ui_config does not use the bounded diagd_read_ui_config helper"
note "daemon: GET /api/ui/config route + bounded ui-config.json reader present"

# ---------------------------------------------------------------------------
# 2. 单测：编译 + 链接 + 运行
# ---------------------------------------------------------------------------
LINKFLAGS=""
if [ "$(uname -s)" = "Darwin" ]; then
    # host 上刚链出来的 Mach-O 没有签名时 exec 会挂住（不是报错），加 ad-hoc 签名。
    LINKFLAGS="-Wl,-adhoc_codesign"
fi

$CC $CFLAGS -c "$HERE/test_diagd_host.c" -o "$OUT/test_diagd_host.o" ||
    fail "compile failed: test_diagd_host.c"
$CC "$OUT/test_diagd_host.o" "$OUT/diagd_core.o" $LINKFLAGS -o "$OUT/test_diagd_host" ||
    fail "link failed: test_diagd_host"
"$OUT/test_diagd_host" || fail "test_diagd_host failed"

# ---------------------------------------------------------------------------
# 3. 守护进程胶水：有 SDK 才做语法门禁
# ---------------------------------------------------------------------------
SDK=$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || true)
if [ -n "$SDK" ] && [ -d "$SDK" ]; then
    order="-isysroot $SDK"
    $CC $OBJCFLAGS $order -fsyntax-only "$HERE/dagu_diagd.mm" ||
        fail "syntax check failed: dagu_diagd.mm (iphoneos $SDK)"
    note "daemon: dagu_diagd.mm clean (-fobjc-arc, $SDK)"
    $CC $IOSSFLAGS $order -fsyntax-only "$HERE/dagu_tcrestore.c" ||
        fail "syntax check failed: dagu_tcrestore.c (iphoneos $SDK)"
    note "daemon: dagu_tcrestore.c clean ($SDK)"
else
    note "daemon: skipped dagu_diagd.mm syntax gate (no iphoneos SDK)"
fi

note "diagd host tests: ok"
exit 0
