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

/* MUTEX_BACKEND_CUSTOM only: how to ask your scheduler which thread is
 * running, so the driver can track who holds each mutex. Not defined by
 * default -- define it yourself, e.g.
 *     #define MUTEX_CUSTOM_CURRENT_THREAD_ID()  ( (uintptr_t)xTaskGetCurrentTaskHandle() )
 * It must return a value unique to the calling thread, and never 0 (reserved
 * for "nobody holds it") or UINTPTR_MAX (reserved for "an interrupt holds
 * it"). Task handles and thread-control-block addresses qualify.
 *  - Defined: mutexLock()/mutexTryLock() refuse a second lock from the holder
 *    with ERROR_MUTEX_ALREADY_LOCKED (instead of spinning forever), and
 *    mutexUnlock() refuses anyone but the holder with ERROR_MUTEX_NOT_OWNER.
 *    A mutex taken in an interrupt belongs to "an interrupt", and only an
 *    interrupt can release it. Adds one uintptr_t to sMutex_t.
 *  - Not defined: no owner tracking -- any thread or interrupt can unlock,
 *    and a thread re-locking a mutex it holds with timeoutMs 0 spins forever.
 * It changes sMutex_t's layout, so define it identically for the driver and
 * everything that includes cMutexDriverPub.h: a compile definition, or in
 * AG_PORT_HEADER (see commonMacros.h). Ignored by the other backends, which
 * get the thread from the OS. */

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

/* Debug logging through the logCallback given to initMutexDriver().
 *  - DEF_TRUE: the callback is required, and failures worth a developer's
 *    attention are logged -- an OS mutex call failing, a thread re-locking a
 *    mutex it holds, an unlock by a non-holder, a mutex used before
 *    mutexInit(), a destroy refused because the mutex is locked, and
 *    interrupts dropped because a waiter list was full (counted in the
 *    interrupt, logged by the next unlock from a thread). Expected outcomes
 *    such as a lock timing out aren't logged. Only failure paths pay
 *    anything; a successful call costs one compare.
 *    Never logged from an interrupt, never recursively, never blocking.
 *  - DEF_FALSE: compiled out completely -- no calls, no message strings, no
 *    state -- and the callback may be NULL. */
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

/*============================================================================
 * CONFIGURATION CHECKS
 * Outside the CUSTOM_MUTEX_DRIVER_CONFIG guard on purpose, so a hand-written
 * config gets checked too. Every setting must be defined: in an #if an
 * undefined name silently counts as 0, so a typo or a missing setting would
 * otherwise quietly pick DEF_FALSE (or backend "none") instead of failing.
 *============================================================================*/
#if !defined( MUTEX_BACKEND ) || \
    ( ( MUTEX_BACKEND != MUTEX_BACKEND_PTHREAD ) && ( MUTEX_BACKEND != MUTEX_BACKEND_WIN32 ) && \
      ( MUTEX_BACKEND != MUTEX_BACKEND_ZEPHYR ) && ( MUTEX_BACKEND != MUTEX_BACKEND_CUSTOM ) )
#error "MUTEX_BACKEND must be MUTEX_BACKEND_PTHREAD, MUTEX_BACKEND_WIN32, MUTEX_BACKEND_ZEPHYR or MUTEX_BACKEND_CUSTOM"
#endif

#if !defined( MUTEX_MAX_ISR_WAITERS ) || ( MUTEX_MAX_ISR_WAITERS < 1 ) || ( MUTEX_MAX_ISR_WAITERS > 255 )
#error "MUTEX_MAX_ISR_WAITERS must be 1..255 (it sizes an array, and the count is a uint8_t)"
#endif

#if !defined( MUTEX_ALLOW_TRY_LOCK_FROM_ISR ) || \
    ( ( MUTEX_ALLOW_TRY_LOCK_FROM_ISR != DEF_TRUE ) && ( MUTEX_ALLOW_TRY_LOCK_FROM_ISR != DEF_FALSE ) )
#error "MUTEX_ALLOW_TRY_LOCK_FROM_ISR must be DEF_TRUE or DEF_FALSE"
#endif

/* 0 (off) or a power of two -- _Alignas/alignas accept nothing else. */
#if !defined( MUTEX_STRUCT_ALIGNMENT_BYTES ) || ( MUTEX_STRUCT_ALIGNMENT_BYTES < 0 ) || \
    ( ( MUTEX_STRUCT_ALIGNMENT_BYTES & ( MUTEX_STRUCT_ALIGNMENT_BYTES - 1 ) ) != 0 )
#error "MUTEX_STRUCT_ALIGNMENT_BYTES must be 0 (off) or a power of two"
#endif

#if !defined( MUTEX_LOGGING_ENABLED ) || \
    ( ( MUTEX_LOGGING_ENABLED != DEF_TRUE ) && ( MUTEX_LOGGING_ENABLED != DEF_FALSE ) )
#error "MUTEX_LOGGING_ENABLED must be DEF_TRUE or DEF_FALSE"
#endif

#if !defined( LOG_FULL_ERROR_MESSAGE ) || \
    ( ( LOG_FULL_ERROR_MESSAGE != DEF_TRUE ) && ( LOG_FULL_ERROR_MESSAGE != DEF_FALSE ) )
#error "LOG_FULL_ERROR_MESSAGE must be DEF_TRUE or DEF_FALSE"
#endif

#if !defined( ERROR_MESSAGE_FULL ) || \
    ( ( ERROR_MESSAGE_FULL != DEF_TRUE ) && ( ERROR_MESSAGE_FULL != DEF_FALSE ) )
#error "ERROR_MESSAGE_FULL must be DEF_TRUE or DEF_FALSE"
#endif

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* C_MUTEX_DRIVER_CONFIG_H */
