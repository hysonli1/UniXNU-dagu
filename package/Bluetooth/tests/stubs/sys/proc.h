/* Compile-only stand-in for <sys/proc.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. Two questions are asked of the process table, both at `kern_ctl`
 * connect time: who is connecting (`proc_pid(current_proc())`), which is what `bt.sk` prints, and
 * nothing else. */
#ifndef DAGU_BT_TEST_STUB_SYS_PROC_H
#define DAGU_BT_TEST_STUB_SYS_PROC_H

#include "types.h"

#include <sys/types.h>

typedef struct stub_proc *proc_t;

extern "C" {
proc_t current_proc(void);
pid_t proc_pid(proc_t p);
}

#endif /* DAGU_BT_TEST_STUB_SYS_PROC_H */
