/*********************************************************************
 * @file cMutexDriverPub.h
 * @brief Public interface for the mutex driver.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
 *********************************************************************/
#include <stdint.h>
#include <stdbool.h>
#include "commonTypes.h"
#include "commonMacros.h"
#include "cMutexDriverConfig.h"
#include "cMutexDriverErrorCodes.h"

#ifndef C_MUTEX_DRIVER_PUB_H
#define C_MUTEX_DRIVER_PUB_H

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
/* pthread_mutex_timedlock()/clock_gettime() need this exposed before the
 * first system header pulls in the C library's feature-selection macros. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <pthread.h>
#include <time.h>
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
/* Without this, windows.h drags in the COM/OLE headers, which #define THIS
 * for C-style COM vtables -- directly clobbering this driver's own THIS
 * singleton pointer (see cMutexDriver.h). */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
#include <zephyr/kernel.h>
#endif
/* MUTEX_BACKEND_CUSTOM needs no native header -- sMutex_t's own 'locked'
 * flag, guarded by CRITICAL_ENTER()/CRITICAL_EXIT(), is the whole primitive. */

#ifdef __cplusplus
extern "C" {
#endif

/*============================================================================
 * TYPES AND STRUCTURES
 *============================================================================*/

/**
 * @brief Function pointer type for re-pending an interrupt, called by
 *        mutexUnlock() for every interrupt it finds recorded as a waiter on
 *        the mutex being released. Platform-specific (NVIC_SetPendingIRQ()
 *        on Cortex-M, a Zephyr equivalent, or your custom scheduler's own
 *        mechanism) -- wired up once via initMutexDriver().
 * @param vectorAddress The vector address that was recorded by IRQ_ENTER()
 *                       when mutexTryLockFromISR() found the mutex busy.
 */
typedef void (*rePendInterruptFunctionPtr_t)( uint32_t const vectorAddress );

/**
 * @brief Function pointer type for waiting on the scheduler. Only used by
 *        MUTEX_BACKEND_CUSTOM: mutexLock() calls this (once) when it finds a
 *        busy mutex instead of blocking on a native primitive. There's no
 *        wake-on-unlock notification back to the scheduler in this design
 *        (see mutexUnlock()'s ISR re-pend path for the interrupt-side
 *        equivalent of that) -- this function is trusted to actually wait
 *        against your scheduler's own tick/timer for up to timeoutMs
 *        (or block indefinitely if timeoutMs is 0) before returning, since
 *        cMutexDriver itself has no portable clock source to enforce that
 *        with on a bare-metal target. Wired up once via initMutexDriver().
 */
typedef void (*yieldFunctionPtr_t)( uint32_t const timeoutMs );

/**
 * @brief One interrupt recorded as waiting on a busy mutex.
 */
typedef struct
{
    uint32_t vectorAddress;
    bool valid;
} sMutexIsrWaiter_t;

/**
 * @brief A single mutex instance. One of these per protected resource --
 *        unlike the other drivers in this codebase, this is not a singleton.
 * @note Zero-initialize (or use mutexInit()) before first use.
 */
typedef struct
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    pthread_mutex_t nativeHandle;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    /* A kernel Mutex object, not a CRITICAL_SECTION -- CRITICAL_SECTION has
     * no timeout API at all (TryEnterCriticalSection is all-or-nothing), so
     * it can't support mutexLock()'s timeoutMs. WaitForSingleObject() takes
     * a millisecond timeout directly (including INFINITE), which is exactly
     * what's needed here. */
    HANDLE nativeHandle;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    struct k_mutex nativeHandle;
#endif
    /* Kept in sync by every backend so mutexIsLocked() is a plain read
     * regardless of backend. For MUTEX_BACKEND_CUSTOM this flag *is* the
     * mutex -- there's no separate nativeHandle to go with it. */
    volatile bool locked;
    sMutexIsrWaiter_t isrWaiters[ MUTEX_MAX_ISR_WAITERS ];
    uint8_t isrWaiterCount;
} sMutex_t;

/*============================================================================
 * DRIVER-WIDE PUBLIC INTERFACE
 *============================================================================*/

/**
 * @brief Initializes the mutex driver. Must be called once before any
 *        mutexXxx() function is used.
 * @param createErrorCallback Pointer to a function for creating errors.
 * @param logCallback Pointer to a function for logging messages.
 * @param rePendInterruptFunction Pointer to a function that re-pends an
 *        interrupt by vector address. May be NULL if nothing on this build
 *        ever calls mutexTryLockFromISR() (e.g. a pure desktop build).
 * @param yieldFunction Pointer to a function that waits on the scheduler for
 *        up to a given timeout (see yieldFunctionPtr_t). Only used by
 *        MUTEX_BACKEND_CUSTOM; may be NULL for every other backend.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t initMutexDriver( createErrorCallback_t createErrorCallback,
                                        logCallback_t logCallback,
                                        rePendInterruptFunctionPtr_t rePendInterruptFunction,
                                        yieldFunctionPtr_t yieldFunction );

#ifdef UNIT_TESTS
/**
 * @brief Test-only hook that resets the mutex driver back to an uninitialized state.
 * @note Compiled only when UNIT_TESTS is defined (see cMutexDriverLib/CMakeLists.txt).
 *       Not present in production/release builds.
 */
extern void resetMutexDriverForTest( void );
#endif

/**
 * @brief Function to get the mutex driver information. This will return a
 *        structure containing accessors to get the module ID, version
 *        string, and other information about the mutex driver.
 * @return sCommonDriverAccessorStruct_t Structure containing accessors to
 *         get the module ID, version string, and other information about the mutex driver.
 */
extern sCommonDriverAccessorStruct_t const * const getMutexDriverInfoAccessors( void );

/*============================================================================
 * PER-MUTEX PUBLIC INTERFACE -- thread context
 *============================================================================*/

/**
 * @brief Initializes a mutex. Call once per sMutex_t before it's used.
 * @param mutex Pointer to the mutex to initialize.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexInit( sMutex_t * const mutex );

/**
 * @brief Tears down a mutex. Do not use it again afterward without calling
 *        mutexInit() on it first.
 * @param mutex Pointer to the mutex to destroy.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexDestroy( sMutex_t * const mutex );

/**
 * @brief Locks a mutex, blocking the calling thread until it's available or
 *        timeoutMs elapses.
 * @note Thread context only. Returns ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT
 *       without attempting anything if called while IRQ_ENTER() has recorded
 *       that we're inside an interrupt -- an interrupt can never be allowed
 *       to block. Use mutexTryLockFromISR() from an interrupt handler instead.
 * @param mutex Pointer to the mutex to lock.
 * @param timeoutMs The timeout in milliseconds to wait for the mutex to become
 *        available. If the timeout is set to zero it will block indefinitely
 *        until the mutex is available.
 * @return sErrorCompact_t structure containing error information. ERROR_NONE
 *         on success, ERROR_TIMEOUT if timeoutMs elapsed without acquiring it.
 */
extern sErrorCompact_t mutexLock( sMutex_t * const mutex, uint32_t const timeoutMs );

/**
 * @brief Attempts to lock a mutex without blocking.
 * @note Thread context only, same interrupt-context restriction as mutexLock().
 * @param mutex Pointer to the mutex to lock.
 * @param acquired Set to true if the mutex was acquired, false if it was already locked.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexTryLock( sMutex_t * const mutex, bool * const acquired );

/**
 * @brief Unlocks a mutex. Safe to call from either thread or interrupt
 *        context (an interrupt that acquired a mutex via mutexTryLockFromISR()
 *        must still be able to release it).
 * @note Re-pends (via the rePendInterruptFunction supplied to initMutexDriver())
 *       every interrupt recorded as waiting on this mutex, then clears the list.
 * @param mutex Pointer to the mutex to unlock.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexUnlock( sMutex_t * const mutex );

/**
 * @brief Reports whether a mutex is currently locked.
 * @param mutex Pointer to the mutex to query.
 * @param isLocked Set to true if locked, false if not. Advisory only -- the
 *        state can change the instant after this returns unless the caller
 *        already holds some other guarantee that it can't.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexIsLocked( sMutex_t const * const mutex, bool * const isLocked );

/*============================================================================
 * PER-MUTEX PUBLIC INTERFACE -- interrupt context
 *============================================================================*/

/**
 * @brief Attempts to lock a mutex from an interrupt handler. Never blocks.
 * @note Interrupt context only -- returns ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT
 *       if IRQ_ENTER() hasn't recorded that we're inside one, since there
 *       would be no vector address to record as a waiter. If the mutex is
 *       busy, this interrupt's vector address (from irqCurrentVector()) is
 *       recorded as a waiter and re-pent by mutexUnlock() once the mutex
 *       frees up, so bailing out here and returning is the correct thing to
 *       do -- the interrupt will simply fire again.
 * @param mutex Pointer to the mutex to lock.
 * @param acquired Set to true if the mutex was acquired, false if it was already locked.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 */
extern sErrorCompact_t mutexTryLockFromISR( sMutex_t * const mutex, bool * const acquired );

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* C_MUTEX_DRIVER_PUB_H */
