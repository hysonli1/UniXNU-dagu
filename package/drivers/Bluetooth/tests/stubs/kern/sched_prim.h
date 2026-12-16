/* Compile-only stand-in for <kern/sched_prim.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtIrqTransport.cpp
 * on a host with no XNU headers.
 *
 * Nothing links against it. The five declarations are the whole scheduling surface the engine's
 * `dagu_bt_irq_wait_frame()` uses, with XNU's arity and types: the wait is armed on the event,
 * `clear_wait` cancels it, and `thread_block` sleeps until the ISR's `thread_wakeup` (or the
 * slice timeout) resumes this thread. A wrong argument count here is the class of mistake that
 * would only surface as a kernel build failure late in a bring-up, which is exactly what this
 * stub exists to catch first. */
#ifndef DAGU_BT_TEST_STUB_KERN_SCHED_PRIM_H
#define DAGU_BT_TEST_STUB_KERN_SCHED_PRIM_H

#include "types.h"
#include "kern/thread.h"

extern "C" void thread_wakeup(event_t event);
extern "C" wait_result_t assert_wait_timeout(event_t event, wait_interrupt_t interruptible,
                                            UINT32 timeout, UINT32 scale_factor);
extern "C" thread_t current_thread(void);
extern "C" wait_result_t clear_wait(thread_t thread, wait_result_t result);
extern "C" void thread_block(thread_continue_t continuation);

#endif /* DAGU_BT_TEST_STUB_KERN_SCHED_PRIM_H */
