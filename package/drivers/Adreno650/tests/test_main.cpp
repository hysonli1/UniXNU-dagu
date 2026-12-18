/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650 GPU host tests — single entry point (Phase 3 domain split).
 *
 * M0 host tests: the stage runner must be ordered, stop on failure, and unwind.
 * The 70 cases live in four domain TUs; this file owns the only non-inline
 * shared host stub (PE_parse_boot_argn), the assertion counter + Check(), and
 * main(), which runs the four domains in order and keeps the historical output
 * contract ("gpu M0 host tests: ok" / "<n> failure(s)").
 */
#include "test_common.h"

/* DebugUtil asks the kernel boot-arg parser for "debug-point-value". Host builds
 * have no PE, so the parser must answer "not present" (0) and must not write through
 * the value pointer. This is the host stand-in for PE_parse_boot_argn (declared
 * extern "C" by DebugUtil.cpp). 返回类型用官方 `boolean_t` 的同一类型 int：
 * arm64 XNU 的 boolean_t 就是 typedef int（mach/arm/boolean.h:70），不是 unsigned。 */
extern "C" int PE_parse_boot_argn(const CHAR8 *arg_string, VOID *arg_ptr, int max_len)
{
    (VOID)arg_string;
    (VOID)arg_ptr;
    (VOID)max_len;
    return false;
}

/* 唯一的断言失败计数（声明在 test_common.h，四个域 TU 通过 Check() 累加）。 */
INT32 failures;

VOID Check(BOOL ok, const CHAR8 *what)
{
    if (!ok) {
        std::printf("FAIL %s\n", what);
        failures++;
    }
}

/* 四个域按 SMMU -> CP -> BO -> Publish 顺序跑。任一域失败只累加 failures，
 * 不提前退出：输出仍是一次汇总，与拆分前的契约一致。 */
INT32 main()
{
    RunSmmuTests();
    RunCpTests();
    RunBoTests();
    RunPublishTests();
    RunDcvsTests();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("gpu M0 host tests: ok\n");
    return 0;
}
