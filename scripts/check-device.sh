#!/usr/bin/env bash
# check-device.sh —— dagu 设备仓的**离线**门禁：不需要设备、不需要内核构建记录。
#
# 三步，全部在 mac 上本机跑通，失败信息直接指到能修的那一层：
#
#   ① package/Common/gate/macho_gate.py --self-test
#      证明 __mod_init_func 槽位 / 静态构造器 / 符号归属三道闸门本身会响：
#      现场编译 0 槽、1 槽（C 构造器）、1 槽 + __GLOBAL__sub_I（C++ 动态初始化）三个目标文件，
#      再让每条断言对着违规目标跑一次，普通对象与归档两侧都要过。
#
#   ② scripts/dagu/check-modules.py --check-unixnu-clean
#      board.toml 引用的 dagu/*.py 是否存在、scripts/dagu/*.py 是否都能编译、
#      CONFIG_XNU_EXTRA_LD_ARCHIVES 里每一条 -force_load 路径是否真的存在（kernel.py 的
#      archive preflight 只看 _ARCHIVE 单数键，看不到 _ARCHIVES 里的路径），以及各归档之间
#      有没有重复的强符号；--check-unixnu-clean 额外确认官方 ../UniXNU/ 没有未提交改动
#      （唯一例外是已知的 drivers/DarwinBoot，这也是 AGENTS.md §0 铁律的机械化。
#      单独跑 `python3 scripts/dagu/check-modules.py` 时这一步是 opt-in，聚合门禁默认打开）。
#
#   ③ package/**/run-host-tests.sh —— 自动发现并逐个运行
#      每个套件在仓库根目录下以 `sh <脚本>` 执行（所有既有套件都从自身路径推导 include，
#      因此与 cwd 无关；这里仍固定在仓库根，与开发者手工运行的姿势一致），输出进各自的
#      日志文件，只把 PASS/FAIL 与耗时打到控制台。失败套件打印其日志尾部，其余套件继续跑完：
#      门禁的价值在于一次给出全部坏消息，而不是第一个。
#
# 退出码：0 = 全部通过；1 = 有任一阶段/套件失败；2 = 环境问题（缺 python3/xcrun、不在仓库根）。
#
# 用法：
#   bash scripts/check-device.sh            # 全部三步
#   bash scripts/check-device.sh --list     # 只列将要运行的 host 测试，不执行
#   PYTHON=python3.12 TEST_TIMEOUT=900 bash scripts/check-device.sh
#
# 不改动任何既有驱动脚本：适配只发生在本脚本的环境变量与调用方式上。

# POSIX sh has no arrays and no `pipefail`, so `sh scripts/check-device.sh` (the natural
# mistake: every other script here is #!/bin/sh) would fail on syntax rather than on a check.
# Re-exec under bash so the invocation style does not matter.
# A shell invoked as `sh` runs bash in POSIX mode, where the arrays and process substitution
# below are parse errors -- `shopt -qo posix` catches that case as well as real /bin/sh.
if [ -z "${BASH_VERSION:-}" ] || shopt -qo posix 2>/dev/null; then
    exec bash "$0" "$@"
fi

set -uo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
PYTHON=${PYTHON:-python3}
TEST_TIMEOUT=${TEST_TIMEOUT:-1800}
cd "$REPO" || exit 2

LOGS=$(mktemp -d "${TMPDIR:-/tmp}/dagu-check-device.XXXXXX") || exit 2
KEEP_LOGS=0
cleanup() {
    if [ "$KEEP_LOGS" -eq 0 ]; then
        rm -rf "$LOGS"
    else
        echo "logs kept: $LOGS"
    fi
}
trap cleanup EXIT INT TERM

START_ALL=$SECONDS

# ---- stage bookkeeping ---------------------------------------------------------------
STAGE_NAMES=()
STAGE_RESULTS=()
STAGE_SECONDS=()

record_stage() { # name result seconds
    STAGE_NAMES+=("$1")
    STAGE_RESULTS+=("$2")
    STAGE_SECONDS+=("$3")
}

banner() {
    printf '\n== %s\n' "$1"
}

# run_with_timeout <seconds> <command...>
# macOS 没有 GNU timeout；用后台 + 看门狗实现，超时返回 124（与 GNU timeout 一致），
# 其它退出码原样返回。这样某个套件卡住（例如在等一个不存在的设备）只会变成一条 FAIL，
# 而不是让整个门禁挂死。
#
# 三处细节都是为了读起来干净：
#   * 看门狗触发时写一个标记文件，用来区分"我们杀掉的"（124）和"自己退成 137"的进程；
#   * bash 会为被 SIGKILL 的子进程打印 `<script>: line N: PID Killed: 9 <cmd>`，那行是
#     壳自己的作业报告、不是测试输出，所以临时把壳的 stderr 挪到 /dev/null，子进程仍通过
#     预先复制好的 fd 9 往真正的日志写；
#   * 子进程正常退出时立刻回收看门狗，不留一个睡到 TEST_TIMEOUT 的 sleep 进程。
run_with_timeout() {
    local limit=$1
    shift
    local status=0 fired
    fired=$(mktemp "${TMPDIR:-/tmp}/dagu-limit-fired.XXXXXX") || return 2
    exec 9>&2
    exec 2>/dev/null
    "$@" 2>&9 &
    local pid=$!
    ( sleep "$limit"; printf timeout >"$fired"; kill -9 "$pid" 2>/dev/null ) >/dev/null 2>&1 &
    local watchdog=$!
    wait "$pid"
    status=$?
    kill "$watchdog" 2>/dev/null
    wait "$watchdog" 2>/dev/null
    exec 2>&9
    exec 9>&-
    if [ -s "$fired" ]; then
        rm -f "$fired"
        return 124
    fi
    rm -f "$fired"
    return $status
}

FAILURES=0

# ---- ① macho gate self-test ----------------------------------------------------------
stage_macho_gate() {
    banner "1/4 macho_gate self-test"
    local begin=$SECONDS log="$LOGS/macho-gate-self-test.log"
    run_with_timeout "$TEST_TIMEOUT" "$PYTHON" package/Common/gate/macho_gate.py --self-test \
        >"$log" 2>&1
    local status=$?
    if [ "$status" -eq 0 ]; then
        sed 's/^/   /' "$log"
        record_stage "macho_gate self-test" PASS $((SECONDS - begin))
        return 0
    fi
    echo "   FAIL (exit $status)"
    sed 's/^/   | /' "$log" | tail -n 40
    record_stage "macho_gate self-test" FAIL $((SECONDS - begin))
    FAILURES=$((FAILURES + 1))
    return 1
}

# ---- ② dagu-cc helper self-test ------------------------------------------------------
stage_dagu_cc() {
    banner "2/4 dagu-cc helper self-test"
    local begin=$SECONDS log="$LOGS/dagu-cc-self-test.log"
    run_with_timeout "$TEST_TIMEOUT" "$PYTHON" scripts/dagu/dagu-cc.py --self-test \
        >"$log" 2>&1
    local status=$?
    if [ "$status" -eq 0 ]; then
        sed 's/^/   /' "$log"
        record_stage "dagu-cc self-test" PASS $((SECONDS - begin))
        return 0
    fi
    echo "   FAIL (exit $status)"
    sed 's/^/   | /' "$log" | tail -n 40
    record_stage "dagu-cc self-test" FAIL $((SECONDS - begin))
    FAILURES=$((FAILURES + 1))
    return 1
}

# ---- ③ module / wiring check ---------------------------------------------------------
stage_check_modules() {
    banner "3/4 check-modules (board wiring, dagu.mk modules, force_load, official checkout)"
    local begin=$SECONDS log="$LOGS/check-modules.log"
    run_with_timeout "$TEST_TIMEOUT" "$PYTHON" scripts/dagu/check-modules.py \
        --device . --check-unixnu-clean >"$log" 2>&1
    local status=$?
    if [ "$status" -eq 0 ]; then
        sed 's/^/   /' "$log"
        record_stage "check-modules" PASS $((SECONDS - begin))
        return 0
    fi
    echo "   FAIL (exit $status)"
    sed 's/^/   | /' "$log"
    record_stage "check-modules" FAIL $((SECONDS - begin))
    FAILURES=$((FAILURES + 1))
    return 1
}

# ---- ③ host test suites --------------------------------------------------------------
SUITE_PATHS=()       # script paths, as discovered
SUITE_PATHS_NAMES=() # suite directories, in run order
SUITE_RESULTS=()
SUITE_SECONDS=()
SUITE_CHECKS=()

discover_suites() {
    SUITE_PATHS=()
    while IFS= read -r script; do
        SUITE_PATHS+=("$script")
    # package/_NO_USE holds retired implementations' suites (e.g. the legacy NativeUfs driver);
    # pruning it keeps archived tests out of the gate.
    done < <(find package -path package/_NO_USE -prune -o -name run-host-tests.sh -type f -print | sort)
}

# 有些套件在末尾打印自己实际跑的检查数（"PASS: 1215 checks" / "93 passed, 0 failed" /
# "ok (10 groups)"），汇总表把日志里最后一条这样的计数抄出来 —— 这样"通过"这一列不会变成
# 一个每次改测试都要手工维护的硬编码数字。"checks" 优先，其次才是 tests/passed/groups。
suite_check_count() { # logfile -> "N checks" or ""
    local log=$1 found
    found=$(grep -Eo '[0-9]+ checks?' "$log" 2>/dev/null | tail -n 1)
    if [ -z "$found" ]; then
        found=$(grep -Eo '[0-9]+ (tests?|test file\(s\)|groups?|passed)' "$log" 2>/dev/null             | tail -n 1)
    fi
    printf '%s' "$found"
}

stage_host_tests() {
    banner "4/4 host test suites (package/**/run-host-tests.sh)"
    local begin=$SECONDS
    discover_suites
    if [ "${#SUITE_PATHS[@]}" -eq 0 ]; then
        echo "   FAIL no run-host-tests.sh under package/"
        record_stage "host test suites" FAIL 0
        FAILURES=$((FAILURES + 1))
        return 1
    fi

    local failures=0
    for script in "${SUITE_PATHS[@]}"; do
        local suite
        suite=$(dirname "$script")
        local log="$LOGS/$(printf '%s' "$suite" | tr '/' '_').log"
        local begin=$SECONDS
        ( cd "$REPO" && run_with_timeout "$TEST_TIMEOUT" sh "$script" ) >"$log" 2>&1
        local status=$?
        local elapsed=$((SECONDS - begin))
        local checks=""
        # A killed suite's log stops mid-suite, so its last "N checks" is a partial count --
        # report counts only for suites that actually finished.
        [ "$status" -eq 0 ] && checks=$(suite_check_count "$log")
        SUITE_PATHS_NAMES+=("$suite")
        SUITE_CHECKS+=("$checks")
        if [ "$status" -eq 0 ]; then
            SUITE_RESULTS+=("PASS")
            printf '   PASS %-34s %3ss  %s\n' "$suite" "$elapsed" "$checks"
        else
            SUITE_RESULTS+=("FAIL")
            local reason="exit $status"
            [ "$status" -eq 124 ] && reason="timeout after ${TEST_TIMEOUT}s"
            [ "$status" -eq 137 ] && reason="killed by SIGKILL"
            printf '   FAIL %-34s %3ss  (%s)\n' "$suite" "$elapsed" "$reason"
            sed 's/^/   | /' "$log" | tail -n 30
            failures=$((failures + 1))
            FAILURES=$((FAILURES + 1))
        fi
        SUITE_SECONDS+=("$elapsed")
    done

    local total=${#SUITE_PATHS[@]}
    local passed=$((total - failures))
    if [ "$failures" -eq 0 ]; then
        record_stage "host test suites ($passed/$total)" PASS $((SECONDS - begin))
        return 0
    fi
    record_stage "host test suites ($passed/$total)" FAIL $((SECONDS - begin))
    return 1
}

# ---- summary -------------------------------------------------------------------------
print_summary() {
    banner "summary"
    printf '   %-6s %-52s %6s\n' "RESULT" "STAGE" "TIME"
    local index
    for index in "${!STAGE_NAMES[@]}"; do
        printf '   %-6s %-52s %5ss\n' "${STAGE_RESULTS[$index]}" \
            "${STAGE_NAMES[$index]}" "${STAGE_SECONDS[$index]}"
    done

    if [ "${#SUITE_RESULTS[@]}" -gt 0 ]; then
        printf '\n   %-6s %-46s %6s  %s\n' "RESULT" "HOST TEST SUITE" "TIME" "CHECKS"
        local index
        for index in "${!SUITE_RESULTS[@]}"; do
            printf '   %-6s %-46s %5ss  %s\n' "${SUITE_RESULTS[$index]}" \
                "${SUITE_PATHS_NAMES[$index]}" "${SUITE_SECONDS[$index]}" \
                "${SUITE_CHECKS[$index]:-}"
        done
    fi

    local suites_pass suites_total
    suites_pass=0
    suites_total=${#SUITE_RESULTS[@]}
    local result
    for result in "${SUITE_RESULTS[@]}"; do
        [ "$result" = "PASS" ] && suites_pass=$((suites_pass + 1))
    done
    printf '\n   SUITES: %d PASS / %d FAIL / %d TOTAL\n' \
        "$suites_pass" "$((suites_total - suites_pass))" "$suites_total"
    printf '   ELAPSED: %ss\n' "$((SECONDS - START_ALL))"
}

# ---- main ----------------------------------------------------------------------------
if [ "${1:-}" = "--list" ]; then
    discover_suites
    if [ "${#SUITE_PATHS[@]}" -gt 0 ]; then
        printf '%s\n' "${SUITE_PATHS[@]}"
    fi
    exit 0
fi

command -v "$PYTHON" >/dev/null 2>&1 || { echo "check-device: $PYTHON not found" >&2; exit 2; }
command -v xcrun >/dev/null 2>&1 || { echo "check-device: xcrun not found (install Xcode)" >&2; exit 2; }

echo "check-device: repo $REPO"
echo "check-device: python $("$PYTHON" -c 'import sys; print(sys.version.split()[0])')"

stage_macho_gate
stage_dagu_cc
stage_check_modules
stage_host_tests
print_summary

if [ "$FAILURES" -ne 0 ]; then
    printf '\ncheck-device: FAIL (%d problem(s))\n' "$FAILURES"
    KEEP_LOGS=1
    exit 1
fi
printf '\ncheck-device: PASS\n'
exit 0
