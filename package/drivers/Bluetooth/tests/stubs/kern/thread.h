/* Compile-only stand-in for <kern/thread.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check package/Bluetooth/DaguBtIrqTransport.cpp
 * and package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. It declares exactly the names the interrupt engine's frame wait and the
 * Skywalk RX pump use, and spells them the way XNU does: `event_t` is a `void *`, `thread_t` a
 * struct pointer, the wait-interrupt constants are ints, `thread_continue_t` is
 * `void (*)(void *, wait_result_t)` (that is the shape both `thread_block()` and
 * `kernel_thread_start()` take in osfmk/kern/thread.h, so one spelling serves both), and
 * `THREAD_CONTINUE_NULL`/`THREAD_NULL` are the null function/thread respectively.
 *
 * `kernel_thread_start()` returning `kern_return_t` is why `kern_return_t`/`KERN_SUCCESS` are here:
 * the real header gets them from <mach/kern_return.h>, which a host has no equivalent of, and the
 * pump compares the return against exactly that constant. NSEC_PER_USEC is XNU's <kern/clock.h>
 * constant; it is repeated here because the stub set is deliberately tiny (a wrong scale factor
 * would turn a 2 ms slice into a 2 ms *or* a 2 us one, so the one legal value is pinned rather
 * than invented). */
#ifndef DAGU_BT_TEST_STUB_KERN_THREAD_H
#define DAGU_BT_TEST_STUB_KERN_THREAD_H

#include "types.h"

/* <mach/kern_return.h>: kern_return_t is an int and success is 0. Declared here rather than in a
 * mach/ stub because thread.h is the only stub that needs it. */
#ifndef DAGU_BT_TEST_STUB_KERN_RETURN_T
#define DAGU_BT_TEST_STUB_KERN_RETURN_T
typedef int kern_return_t;
#endif
#ifndef KERN_SUCCESS
#define KERN_SUCCESS 0
#endif

typedef void *event_t;
typedef struct stub_thread *thread_t;
typedef int wait_interrupt_t;
typedef int wait_result_t;

#define THREAD_UNINT 1
#define THREAD_AWAKENED 0

/* `thread_block(thread_continue_t)`'s argument and `kernel_thread_start()`'s first one. The "no
 * continuation" spelling is a null one, and the "no thread" spelling is a null thread_t. */
typedef void (*thread_continue_t)(void *, wait_result_t);
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define THREAD_NULL          ((thread_t)0)

#ifndef NSEC_PER_USEC
#define NSEC_PER_USEC 1000ull
#endif

extern "C" {
/* osfmk/kern/thread.h: spawn a kernel thread, then drop the starter's reference with
 * thread_deallocate(). There is no join. */
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter,
                                  thread_t *new_thread);
void thread_deallocate(thread_t thread);
}

#endif /* DAGU_BT_TEST_STUB_KERN_THREAD_H */
