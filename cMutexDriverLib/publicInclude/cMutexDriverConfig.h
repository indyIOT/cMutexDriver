/** ***********************************************
 * @file cMutexDriverConfig.h
 * @brief Overridable configuration of the mutex driver.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "commonMacros.h"
#ifndef C_MUTEX_DRIVER_CONFIG_H
#define C_MUTEX_DRIVER_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

/*============================================================================
 * BACKEND SELECTION
 *============================================================================*/
#define MUTEX_BACKEND_PTHREAD                                                1
#define MUTEX_BACKEND_WIN32                                                  2
#define MUTEX_BACKEND_ZEPHYR                                                 3
#define MUTEX_BACKEND_CUSTOM                                                 4

#ifndef CUSTOM_MUTEX_DRIVER_CONFIG

/* Pick a backend by defining MUTEX_BACKEND before this header is first
 * included (e.g. as a compiler command-line define) if auto-detection below
 * picks the wrong one for your build. */
#ifndef MUTEX_BACKEND
    #if defined( _WIN32 )
        #define MUTEX_BACKEND MUTEX_BACKEND_WIN32
    #elif defined( __ZEPHYR__ )
        #define MUTEX_BACKEND MUTEX_BACKEND_ZEPHYR
    #elif defined( __unix__ ) || defined( __APPLE__ )
        #define MUTEX_BACKEND MUTEX_BACKEND_PTHREAD
    #else
        /* No known OS/RTOS detected -- fall back to the bare-metal spin/yield
         * implementation that runs against a custom scheduler. */
        #define MUTEX_BACKEND MUTEX_BACKEND_CUSTOM
    #endif
#endif // MUTEX_BACKEND

/* How many distinct interrupts a single mutex can remember as "waiting" at
 * once. mutexTryLockFromISR() records the calling interrupt's vector address
 * here when the mutex is busy; mutexUnlock() walks this list and re-pends
 * every entry in it. Past this many *distinct* waiters on the same mutex at
 * the same time, mutexTryLockFromISR() returns ERROR_MUTEX_ISR_WAITER_LIST_FULL
 * instead of silently dropping one. */
#ifndef MUTEX_MAX_ISR_WAITERS
#define MUTEX_MAX_ISR_WAITERS                                                4
#endif

/* Whether mutexTryLock() may be called from interrupt context.
 *  - DEF_FALSE (default): mutexTryLock() refuses inside an interrupt and
 *    returns ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT, so a thread-only API
 *    can't be used from an ISR by accident. ISRs must call
 *    mutexTryLockFromISR() directly.
 *  - DEF_TRUE: inside an interrupt, mutexTryLock() hands off to
 *    mutexTryLockFromISR(). Nothing blocks, and if the mutex is busy the
 *    interrupt is recorded as a waiter and re-pended by mutexUnlock(). Turn
 *    this on for code that is shared between threads and ISRs (e.g.
 *    cCircularBufferDriver via MUTEX_IF_IRQ_TRY()).
 * mutexLock() is never allowed from interrupt context, whatever this is set to.
 * The library and everything that includes it must be built with the same
 * value, so set it as a compile definition on the mutex driver target. */
#ifndef MUTEX_ALLOW_TRY_LOCK_FROM_ISR
#define MUTEX_ALLOW_TRY_LOCK_FROM_ISR                                        DEF_FALSE
#endif

/* Optional: force sMutex_t to this alignment (and, as a consequence, pad its
 * size to a multiple of it too). Set it to the cache line size (e.g. 32 or
 * 64) to keep two mutexes sitting next to each other in an array from
 * sharing a cache line and ping-ponging between cores that each hold a
 * different one.
 *
 * Off (0) by default, because:
 *  - parts without a data cache (RP2040/Raspberry Pi Pico, most Cortex-M0+)
 *    get nothing for it but wasted RAM, and
 *  - cCircularBufferDriver embeds mutexes in a #pragma pack(1) control block
 *    and hard-codes sizeof(sMutex_t) -- turning this on there means updating
 *    CIRCULAR_BUFFER_MUTEX_SIZE_BYTES and the opaque handle's alignment. */
#ifndef MUTEX_STRUCT_ALIGNMENT_BYTES
#define MUTEX_STRUCT_ALIGNMENT_BYTES                                         0
#endif

#ifndef MUTEX_LOGGING_ENABLED
#define MUTEX_LOGGING_ENABLED                                                DEF_TRUE
#endif

#ifndef LOG_FULL_ERROR_MESSAGE
#define LOG_FULL_ERROR_MESSAGE                                               DEF_TRUE
#endif

#ifndef ERROR_MESSAGE_FULL
#define ERROR_MESSAGE_FULL                                                   DEF_TRUE
#endif


#endif // CUSTOM_MUTEX_DRIVER_CONFIG
#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* C_MUTEX_DRIVER_CONFIG_H */
