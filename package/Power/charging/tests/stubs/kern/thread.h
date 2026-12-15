/* Compile-only stand-in for <kern/thread.h>, used ONLY by
 * package/Power/charging/tests/run-host-tests.sh to type-check package/Power/charging/DaguCharging.cpp on a
 * host with no XNU headers.
 *
 * It declares exactly the two exports the driver's supervisor thread uses plus the two type names it
 * spells, with the real ABI:
 *
 *   kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter,
 *                                     thread_t *new_thread);
 *   void thread_deallocate(thread_t thread);
 *
 * `thread_continue_t` is `void (*)(void *, wait_result_t)`; wait_result_t is an int and kern_return_t an
 * int on arm64, so INT32/void* below are the same ABI (D-019's extern "C" exception, narrowed to the type
 * spelling). THREAD_NULL is the null thread_t the driver initialises its handle with. Nothing links
 * against this.
 */
#ifndef DAGU_CHG_TEST_STUB_KERN_THREAD_H
#define DAGU_CHG_TEST_STUB_KERN_THREAD_H

#include "types.h"

typedef void *thread_t;
typedef INT32 kern_return_t;
typedef INT32 wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);

#define THREAD_NULL ((thread_t)0)
#define KERN_SUCCESS 0

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter,
                                 thread_t *new_thread);
void thread_deallocate(thread_t thread);
}

#endif /* DAGU_CHG_TEST_STUB_KERN_THREAD_H */
