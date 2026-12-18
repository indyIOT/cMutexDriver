/** ***********************************************
 * @file kernel.h (Zephyr simulation, unit tests only)
 * @brief Desktop stand-in for the few Zephyr kernel calls cMutexDriver's
 *        MUTEX_BACKEND_ZEPHYR uses, so that backend's code can be compiled
 *        and run by the normal unit tests (cMutexDriverZephyrSimTest).
 * @note NOT Zephyr. Only the behaviour the driver relies on is copied:
 *         - k_sem_take()/k_sem_give()/k_sem_init() on a counting semaphore,
 *           with K_NO_WAIT, K_FOREVER and K_MSEC() timeouts.
 *         - k_current_get() is unique per thread.
 *         - k_is_in_isr() is true inside a simulated interrupt, i.e. between
 *           IRQ_ENTER() and IRQ_EXIT() (desktop tests run interrupts on
 *           ordinary threads).
 *       Nothing is ever torn down: Zephyr has no k_sem destroy either.
 *       Things this can't show: Zephyr's scheduling, real ISR restrictions.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#ifndef ZEPHYR_KERNEL_SIM_H
#define ZEPHYR_KERNEL_SIM_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Timeout in milliseconds; -1 forever, 0 no wait. */
typedef struct
{
    int64_t ms;
} k_timeout_t;

#define K_NO_WAIT                   ( (k_timeout_t){ 0 } )
#define K_FOREVER                   ( (k_timeout_t){ -1 } )
#define K_MSEC( ms )                ( (k_timeout_t){ (int64_t)( ms ) } )

/** @brief Opaque thread identity, as in Zephyr. */
struct k_thread;
typedef struct k_thread * k_tid_t;

/** @brief Semaphore. The handle is created by k_sem_init(). */
struct k_sem
{
    void * simHandle;
};

extern int k_sem_init( struct k_sem * sem, unsigned int initialCount, unsigned int limit );
/** @return 0 if taken, -EBUSY (K_NO_WAIT) or -EAGAIN (timed out) otherwise. */
extern int k_sem_take( struct k_sem * sem, k_timeout_t timeout );
extern void k_sem_give( struct k_sem * sem );
extern k_tid_t k_current_get( void );
extern bool k_is_in_isr( void );

#ifdef __cplusplus
}
#endif
#endif /* ZEPHYR_KERNEL_SIM_H */
