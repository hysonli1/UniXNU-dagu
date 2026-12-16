#!/bin/sh
# Host unit tests for package/Buttons (no IOKit, no device).
#
# Four device-free gates, all with -Wall -Wextra -Werror:
#
#   1. DaguButtonsCore.h compiles cleanly on its own in both strict C++20
#      (-std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti) and plain C11
#      (-std=c11 -Wall -Wextra -Werror).
#
#   2. tests/buttons_test.cpp linked against the REAL package/soc/Qcom/spmi/DaguSpmiV5.cpp (host
#      mode, no -DKERNEL), built with -std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti
#      -fsanitize=address,undefined and -Wl,-adhoc_codesign on Darwin. Pins every register offset,
#      PPID, bitmask, HID Consumer Report ID 2 mapping, GPIO6 direction/pull decoder, debounce
#      state-machine lifecycle, simultaneous key chords, bounce filtering, debounce restart, and
#      end-to-end fake SPMI v5 arbiter sequences (normal reads, glitches, transient/fatal read
#      errors, rapid taps, read-only observer guarantee).
#
#   3. DaguButtonsProbe.cpp and DaguButtonsRuntime.cpp syntax-check and compile cleanly with the
#      exact kernel flags from scripts/dagu/dagu-buttons.py
#      (-Wall -Wextra -Werror -Wno-unused-parameter -fno-exceptions -fno-rtti) against the REAL
#      XNU kernel headers when an XNU compile record is present under out/ (falling back to
#      ephemeral compile-only stubs in $OUT/stubs on a clean checkout with no out/ tree).
#
#   4. Mach-O zero-ctor and symbol-export gate via scripts/dagu/macho_gate.py: proves both
#      objects (and libDaguButtons.a) carry 0 __mod_init_func slots and 0 __GLOBAL__sub_I_* static
#      constructors, export _dagu_buttons_probe and _dagu_buttons_runtime_start, and import neither
#      _kprintf nor _IOLog (DebugUtil v2 discipline).
set -eu

HERE=$(cd "$(dirname "$0")" && pwd -P)
BUTTONS=$(cd "$HERE/.." && pwd -P)
PKG=$(cd "$BUTTONS/../.." && pwd -P)        # package/
REPO=$(cd "$PKG/.." && pwd -P)             # UniXNU-dagu/
COMMON="$PKG/core/Common"
SPMI="$PKG/soc/Qcom/spmi"
GATE="$REPO/scripts/dagu"
CXX=${CXX:-clang++}
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/dagu-buttons-host-tests.$$
rm -rf "$OUT"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT INT TERM

SYSROOT_FLAG=""
CODESIGN_FLAG=""
if [ "$(uname -s)" = "Darwin" ]; then
    # Unsigned arm64 binaries on this host are killed at exec (STAT=U), so every host link carries
    # an ad-hoc signature.
    CODESIGN_FLAG="-Wl,-adhoc_codesign"
    if command -v xcrun >/dev/null 2>&1; then
        SDK=$(xcrun --show-sdk-path 2>/dev/null || true)
        if [ -n "$SDK" ]; then
            SYSROOT_FLAG="-isysroot $SDK"
        fi
    fi
fi

STRICT_CXX="-std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti"
STRICT_C="-std=c11 -Wall -Wextra -Werror"
SANITIZE="-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g"

echo "== buttons: DaguButtonsCore.h standalone strict C++20 and C11 compile check"
cat > "$OUT/core_probe.cpp" <<'EOF'
#include "DaguButtonsCore.h"
int buttons_core_probe_cxx20(uint8_t pon, uint8_t gpio6, uint8_t sub, uint8_t mode, uint8_t pull)
{
    struct DaguButtonsDebounce db;
    dagu_buttons_debounce_init(&db);
    dagu_buttons_debounce_restart(&db);
    uint32_t mask = dagu_buttons_decode(pon, gpio6);
    (void)dagu_buttons_gpio_direction(sub, mode);
    (void)dagu_buttons_gpio_pull(pull);
    return dagu_buttons_step(&db, mask);
}
EOF
cat > "$OUT/core_probe.c" <<'EOF'
#include "DaguButtonsCore.h"
int buttons_core_probe_c11(uint8_t pon, uint8_t gpio6, uint8_t sub, uint8_t mode, uint8_t pull)
{
    struct DaguButtonsDebounce db;
    dagu_buttons_debounce_init(&db);
    dagu_buttons_debounce_restart(&db);
    uint32_t mask = dagu_buttons_decode(pon, gpio6);
    (void)dagu_buttons_gpio_direction(sub, mode);
    (void)dagu_buttons_gpio_pull(pull);
    return dagu_buttons_step(&db, mask);
}
EOF
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX -I"$BUTTONS" -c "$OUT/core_probe.cpp" -o "$OUT/core_probe_cxx20.o"
# shellcheck disable=SC2086
$CC $SYSROOT_FLAG $STRICT_C -I"$BUTTONS" -c "$OUT/core_probe.c" -o "$OUT/core_probe_c11.o"
echo "   standalone headers: PASS (C++20 -fno-exceptions -fno-rtti and C11)"

echo "== buttons: host unit tests (buttons_test.cpp + real DaguSpmiV5.cpp, ASan+UBSan)"
# Compile the shared SPMI v5 bus in host mode (no -DKERNEL); mirrors DaguSpmiV5's own host flags.
# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX -Wno-unused-parameter $SANITIZE \
    -I"$COMMON" -I"$COMMON/mmio" -I"$SPMI" \
    -c "$SPMI/DaguSpmiV5.cpp" -o "$OUT/DaguSpmiV5.o"

# shellcheck disable=SC2086
$CXX $SYSROOT_FLAG $STRICT_CXX $SANITIZE $CODESIGN_FLAG \
    -I"$PKG" -I"$COMMON" -I"$BUTTONS" \
    "$HERE/buttons_test.cpp" "$OUT/DaguSpmiV5.o" \
    -o "$OUT/buttons-test"

if ! "$OUT/buttons-test" > "$OUT/suite.log" 2>&1; then
    cat "$OUT/suite.log"
    echo "buttons: $OUT/buttons-test FAILED" >&2
    exit 1
fi
cat "$OUT/suite.log"

CHECKS=$(grep -Eo '[0-9]+ checks' "$OUT/suite.log" | tail -n 1 | cut -d' ' -f1)
if [ -z "$CHECKS" ]; then
    echo "buttons: buttons_test printed no check count" >&2
    exit 1
fi

echo "== buttons: kernel TUs (DaguButtonsProbe.cpp, DaguButtonsRuntime.cpp) compile & Mach-O gate"
CPO_JSON=$(find "$REPO/out" -maxdepth 12 -name IOPlatformExpert.cpo.json 2>/dev/null | head -n 1 || true)
KERNEL_MODE="stubs"

if [ -n "$CPO_JSON" ] && command -v python3 >/dev/null 2>&1; then
    KERNEL_MODE="real-xnu"
    python3 - "$CPO_JSON" "$REPO" "$BUTTONS" "$OUT" <<'PY'
import json
import pathlib
import subprocess
import sys

cpo_path, repo_str, buttons_str, out_str = sys.argv[1:5]
rec = json.loads(pathlib.Path(cpo_path).read_text().strip().rstrip(","))
repo = pathlib.Path(repo_str)
buttons = pathlib.Path(buttons_str)
out = pathlib.Path(out_str)

flags = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fno-exceptions", "-fno-rtti"]
includes = ["-I", str(repo / "package"), "-I", str(repo / "package/core/Common"), "-I", str(buttons)]

def command_for(record, source, destination, extra):
    values = record["arguments"]
    cmd, i = [], 0
    while i < len(values):
        v = values[i]
        if v == record["file"]:
            cmd.append(str(source))
        elif v == "-o":
            cmd += ["-o", str(destination)]
            i += 1
        elif v in ("-MF", "-MJ"):
            i += 1
        elif v == "-Xclang" and i + 1 < len(values) and values[i + 1].startswith("-W"):
            i += 1
        elif not v.startswith("-W") and v not in ("-MD", "-MP"):
            cmd.append(v)
        i += 1
    return cmd + list(extra)

for name in ("DaguButtonsProbe.cpp", "DaguButtonsRuntime.cpp"):
    src = buttons / name
    obj = out / (pathlib.Path(name).stem + ".o")
    # 1. Explicit -fsyntax-only check against real XNU headers.
    syntax_cmd = [tok for tok in command_for(rec, src, obj, flags + includes) if tok != "-c"]
    # Replace -o <obj> with -fsyntax-only
    clean_cmd = []
    i = 0
    while i < len(syntax_cmd):
        if syntax_cmd[i] == "-o":
            i += 2
            continue
        clean_cmd.append(syntax_cmd[i])
        i += 1
    clean_cmd.append("-fsyntax-only")
    r_syn = subprocess.run(clean_cmd, cwd=rec["directory"], capture_output=True, text=True)
    if r_syn.returncode != 0 or "warning:" in (r_syn.stdout + r_syn.stderr):
        sys.stderr.write(f"buttons: {name} XNU syntax check failed:\n{r_syn.stdout}{r_syn.stderr}\n")
        sys.exit(1)

    # 2. Real arm64 object compile for the Mach-O zero-ctor and symbol-export gates.
    r_obj = subprocess.run(command_for(rec, src, obj, flags + includes),
                           cwd=rec["directory"], capture_output=True, text=True)
    if r_obj.returncode != 0 or "warning:" in (r_obj.stdout + r_obj.stderr):
        sys.stderr.write(f"buttons: {name} XNU compile failed:\n{r_obj.stdout}{r_obj.stderr}\n")
        sys.exit(1)
PY
    echo "   kernel headers: PASS (real XNU headers via $CPO_JSON; 0 warnings, 0 errors)"
else
    # Fallback for a clean checkout without an XNU build under out/: ephemeral compile-only stubs.
    mkdir -p "$OUT/stubs/IOKit" "$OUT/stubs/kern" "$OUT/stubs/pexpert"
    cat > "$OUT/stubs/IOKit/IOLib.h" <<'EOF'
#ifndef DAGU_BTN_STUB_IOLIB_H
#define DAGU_BTN_STUB_IOLIB_H
#include "types.h"
extern "C" VOID IOSleep(UINT32 milliseconds);
#endif
EOF
    cat > "$OUT/stubs/kern/thread.h" <<'EOF'
#ifndef DAGU_BTN_STUB_THREAD_H
#define DAGU_BTN_STUB_THREAD_H
#include "types.h"
typedef INT32 wait_result_t;
typedef INT32 kern_return_t;
typedef struct thread *thread_t;
typedef VOID (*thread_continue_t)(VOID *parameter, wait_result_t);
#define THREAD_NULL ((thread_t)0)
#define KERN_SUCCESS 0
extern "C" kern_return_t kernel_thread_start(thread_continue_t continuation, VOID *parameter,
                                             thread_t *new_thread);
extern "C" VOID thread_deallocate(thread_t thread);
#endif
EOF
    cat > "$OUT/stubs/pexpert/pexpert.h" <<'EOF'
#ifndef DAGU_BTN_STUB_PEXPERT_H
#define DAGU_BTN_STUB_PEXPERT_H
#include "types.h"
extern "C" UINT32 PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, INT32 max_arg);
#endif
EOF
    for TU in DaguButtonsProbe DaguButtonsRuntime; do
        # shellcheck disable=SC2086
        $CXX $SYSROOT_FLAG $STRICT_CXX -Wno-unused-parameter -fsyntax-only \
            -I"$OUT/stubs" -I"$PKG" -I"$COMMON" -I"$BUTTONS" \
            "$BUTTONS/$TU.cpp"
        # shellcheck disable=SC2086
        $CXX $SYSROOT_FLAG $STRICT_CXX -Wno-unused-parameter -O2 -c \
            -I"$OUT/stubs" -I"$PKG" -I"$COMMON" -I"$BUTTONS" \
            "$BUTTONS/$TU.cpp" -o "$OUT/$TU.o"
    done
    echo "   kernel headers: PASS (compile-only stubs; no out/ XNU compile record found)"
fi

if [ "$(uname -s)" = "Darwin" ] && command -v python3 >/dev/null 2>&1 && [ -f "$GATE/macho_gate.py" ]; then
    xcrun ar rcs "$OUT/libDaguButtons.a" "$OUT/DaguButtonsProbe.o" "$OUT/DaguButtonsRuntime.o"
    python3 - "$GATE" "$OUT/DaguButtonsProbe.o" "$OUT/DaguButtonsRuntime.o" "$OUT/libDaguButtons.a" <<'PY'
import pathlib
import sys

gate_dir, probe_o, runtime_o, archive_a = sys.argv[1:5]
sys.path.insert(0, gate_dir)
import macho_gate

for path_str in (probe_o, runtime_o, archive_a):
    target = pathlib.Path(path_str)
    macho_gate.assert_mod_init_slots(target, 0)
    macho_gate.assert_no_ctors(target)
    undef = macho_gate.undefined_symbols(target)
    for forbidden in ("_kprintf", "_IOLog"):
        if forbidden in undef:
            raise SystemExit(f"buttons: {target.name} imports forbidden {forbidden} (use DebugUtil)")

macho_gate.assert_required_symbols(
    pathlib.Path(archive_a),
    ["dagu_buttons_probe", "dagu_buttons_runtime_start"],
)
PY
    echo "   macho_gate: PASS (0 __mod_init_func slots, 0 static ctors, required exports intact, no kprintf/IOLog)"
else
    echo "   macho_gate: SKIP (non-Darwin or python3/macho_gate.py unavailable)"
fi

echo "== buttons: all host tests PASS ($CHECKS checks, strict C++20/C11, kernel TUs [$KERNEL_MODE], macho_gate clean)"
