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

/* Every setting is checked at the end of cMutexDriverConfig.h. */

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
/* No feature macro (_POSIX_C_SOURCE) here: one only works if it's defined
 * before the first system header of a file, which a header included after
 * others can't promise. This header only needs the pthread_mutex_t type,
 * which <pthread.h> always declares. cMutexDriver.c itself needs
 * clock_gettime()/pthread_mutex_timedlock(), so the build defines
 * _POSIX_C_SOURCE=200809L for it -- see cmutexdriver_apply_posix_settings()
 * in cMutexDriverLib/CMakeLists.txt. Building it without that CMake file?
 * Add -D_POSIX_C_SOURCE=200809L for cMutexDriver.c yourself. */
#include <pthread.h>
#include <time.h>
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
/* No <windows.h> here, on purpose: it #defines ERROR_INVALID_PARAMETER,
 * ERROR_TIMEOUT and three more common error names with Windows' own values,
 * which would silently renumber them in every file that includes this
 * header. sMutex_t uses plain C types for its two Windows fields instead
 * (checked against HANDLE/DWORD in cMutexDriver.c); only the driver's own
 * source includes <windows.h>, through include/cMutexDriverWindows.h. */
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
#include <zephyr/kernel.h>
#endif
/* MUTEX_BACKEND_CUSTOM needs no native header -- sMutex_t's own 'locked'
 * flag, guarded by CRITICAL_ENTER( S )/CRITICAL_EXIT( S ), is the whole primitive. */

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
 *        MUTEX_BACKEND_CUSTOM: mutexLock() calls this when it finds a busy
 *        mutex instead of blocking on a native primitive. There's no
 *        wake-on-unlock notification back to the scheduler in this design
 *        (see mutexUnlock()'s ISR re-pend path for the interrupt-side
 *        equivalent of that).
 *        - timeoutMs > 0: called once. It is trusted to actually wait
 *          against your scheduler's own tick/timer for up to timeoutMs
 *          before returning, since cMutexDriver itself has no portable clock
 *          source to enforce that with on a bare-metal target. The mutex is
 *          checked one more time afterward.
 *        - timeoutMs == 0 ("wait forever"): mutexLock() keeps calling this
 *          with 0 and re-checking the mutex until it gets it. Each call
 *          should give other threads a turn and then return.
 *        If no yield function was registered, timeoutMs == 0 spins on the
 *        mutex instead, and timeoutMs > 0 gives up after a single check.
 *        Wired up once via initMutexDriver().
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
 * @note Call mutexInit() before first use. Zero-filling is NOT enough: a
 *       zeroed native handle isn't a valid mutex on Win32 or Zephyr. Every
 *       other call returns ERROR_UNINITIALIZED for a mutex that hasn't been
 *       through mutexInit(), or has been through mutexDestroy() since (see
 *       initMarker below).
 */
/* Optional forced alignment for sMutex_t -- see MUTEX_STRUCT_ALIGNMENT_BYTES
 * in cMutexDriverConfig.h. Expands to nothing when that is 0 (the default). */
#if ( MUTEX_STRUCT_ALIGNMENT_BYTES > 0 )
#define MUTEX_STRUCT_ALIGNAS                AG_ALIGNAS( MUTEX_STRUCT_ALIGNMENT_BYTES )
#else
#define MUTEX_STRUCT_ALIGNAS
#endif

typedef struct
{
    /* MUTEX_STRUCT_ALIGNAS goes on whichever member comes first for the
     * selected backend. When enabled, that forces the whole struct to
     * MUTEX_STRUCT_ALIGNMENT_BYTES alignment and pads its size to a multiple
     * of it (see cMutexDriverConfig.h).
     *
     * Member order is chosen so the struct has as little padding as possible:
     * biggest/pointer-sized first, then the 4-byte-aligned waiter list and
     * owner ID, then the single-byte fields packed together at the end. On
     * 64-bit Win32 that keeps sMutex_t at 48 bytes, which
     * cCircularBufferDriver hard-codes (CIRCULAR_BUFFER_MUTEX_SIZE_BYTES). */
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    MUTEX_STRUCT_ALIGNAS pthread_mutex_t nativeHandle;
    /* Which thread holds the mutex, as a per-thread token (the address of a
     * thread-local in cMutexDriver.c), 0 when nobody does. Not a pthread_t:
     * pthread_t has no "nobody" value, and the owner must be cleared on
     * unlock -- see isHeldByCaller() in cMutexDriver.c for why. Lets
     * mutexLock() refuse to deadlock on a mutex the caller already holds,
     * and mutexUnlock() refuse to release one it doesn't. */
    volatile uintptr_t ownerToken;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    /* A kernel Mutex object, not a CRITICAL_SECTION -- CRITICAL_SECTION has
     * no timeout API at all (TryEnterCriticalSection is all-or-nothing), so
     * it can't support mutexLock()'s timeoutMs. WaitForSingleObject() takes
     * a millisecond timeout directly (including INFINITE), which is exactly
     * what's needed here. */
    MUTEX_STRUCT_ALIGNAS void * nativeHandle; /* a Win32 HANDLE */
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    /* A binary semaphore, not a k_mutex: Zephyr forbids k_mutex_lock() and
     * k_mutex_unlock() from an interrupt (even with K_NO_WAIT), while
     * k_sem_take( K_NO_WAIT ) and k_sem_give() are allowed there -- and
     * mutexTryLockFromISR() needs exactly that. The cost: k_sem has no
     * priority inheritance, so while a low-priority thread holds the mutex a
     * medium-priority thread can run ahead of a high-priority one waiting on
     * it. Keep held sections short. */
    MUTEX_STRUCT_ALIGNAS struct k_sem nativeHandle;
    /* Which thread holds the mutex: NULL while it's free, a reserved marker
     * while an interrupt holds it. k_sem has no owner of its own, so the
     * driver tracks it --
     * lets mutexLock() refuse a second lock from the holder (a semaphore
     * would just deadlock) and mutexUnlock() refuse anyone else. */
    k_tid_t volatile ownerThread;
#endif
    /* For MUTEX_BACKEND_CUSTOM there is no nativeHandle, so this is the first
     * member and carries the optional alignment instead. */
#if ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM )
    MUTEX_STRUCT_ALIGNAS sMutexIsrWaiter_t isrWaiters[ MUTEX_MAX_ISR_WAITERS ];
#else
    sMutexIsrWaiter_t isrWaiters[ MUTEX_MAX_ISR_WAITERS ];
#endif
#if ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
    /* Who holds the mutex: MUTEX_CUSTOM_CURRENT_THREAD_ID() of the holding
     * thread, UINTPTR_MAX if an interrupt took it, 0 when nobody does. See
     * MUTEX_CUSTOM_CURRENT_THREAD_ID in cMutexDriverConfig.h. */
    volatile uintptr_t ownerThread;
#endif
#if ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    /* Which thread holds the mutex, 0 when nobody does (Windows never hands
     * out thread ID 0). Win32 mutexes are recursive -- the owning thread can
     * lock again and must unlock that many times -- so without this a second
     * lock from the same thread would quietly nest, and one unlock would
     * make 'locked' read false while the mutex is in fact still held. */
    volatile uint32_t ownerThreadId; /* a Win32 thread ID (DWORD) */
#endif
    /* Kept in sync by every backend so mutexIsLocked() is a plain read
     * regardless of backend. For MUTEX_BACKEND_CUSTOM this flag *is* the
     * mutex -- there's no separate nativeHandle to go with it. */
    volatile bool locked;
    uint8_t isrWaiterCount;
    /* Set to a fixed value by mutexInit() and cleared by mutexDestroy();
     * every other call checks it first and returns ERROR_UNINITIALIZED if
     * it's wrong. Catches a zero-filled, never-initialized or destroyed
     * mutex every time; random garbage has a 1 in 65536 chance of passing.
     * Two bytes so 64-bit Win32 stays at 48 bytes. */
    uint16_t initMarker;
} sMutex_t;

#if ( MUTEX_STRUCT_ALIGNMENT_BYTES > 0 )
AG_STATIC_ASSERT( AG_ALIGNOF( sMutex_t ) == MUTEX_STRUCT_ALIGNMENT_BYTES,
                  "sMutex_t must be aligned to exactly MUTEX_STRUCT_ALIGNMENT_BYTES" );
AG_STATIC_ASSERT( ( sizeof( sMutex_t ) % MUTEX_STRUCT_ALIGNMENT_BYTES ) == 0,
                  "sizeof(sMutex_t) must be a multiple of MUTEX_STRUCT_ALIGNMENT_BYTES" );
#endif

/*============================================================================
 * DRIVER-WIDE PUBLIC INTERFACE
 *============================================================================*/

/**
 * @brief Initializes the mutex driver. Must be called once before any
 *        mutexXxx() function is used: until it has succeeded, every one of
 *        them returns ERROR_UNINITIALIZED and does nothing.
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
extern sCommonDriverAccessorStruct_t const * getMutexDriverInfoAccessors( void );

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
 * @note The mutex must be unlocked -- even its holder must unlock before
 *       destroying -- and this must be called from a thread, not an ISR.
 *       Either mistake is refused with nothing torn down, so the mutex stays
 *       usable.
 * @note Destroying a mutex other threads might still lock is the caller's
 *       bug, as with any mutex API: the "unlocked" check and the teardown
 *       aren't one atomic step, so a lock landing in between can't always be
 *       caught (pthread reports it as ERROR_MUTEX_NATIVE_CALL_FAILED).
 * @param mutex Pointer to the mutex to destroy.
 * @return ERROR_NONE on success; ERROR_NULL_POINTER; ERROR_UNINITIALIZED if
 *         it was never initialized or is already destroyed;
 *         ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT;
 *         ERROR_MUTEX_DESTROY_WHILE_LOCKED; ERROR_MUTEX_NATIVE_CALL_FAILED if
 *         the OS refused (the mutex is left working).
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
 *         on success, ERROR_MUTEX_PEND_TIMEOUT if timeoutMs elapsed without
 *         acquiring it, ERROR_MUTEX_ALREADY_LOCKED if the calling thread
 *         already holds it (pthread, Win32, Zephyr, and custom with
 *         MUTEX_CUSTOM_CURRENT_THREAD_ID -- the mutex is not recursive), ERROR_MUTEX_NATIVE_CALL_FAILED if the OS wait
 *         failed for any other reason (e.g. a bad handle), ERROR_UNINITIALIZED
 *         if mutexInit() hasn't been called on it.
 */
extern sErrorCompact_t mutexLock( sMutex_t * const mutex, uint32_t const timeoutMs );

/**
 * @brief Attempts to lock a mutex without blocking.
 * @note Thread context only by default: called while IRQ_ENTER() has recorded
 *       that we're inside an interrupt it sets acquired = false and returns
 *       ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT. If MUTEX_ALLOW_TRY_LOCK_FROM_ISR
 *       is DEF_TRUE (cMutexDriverConfig.h) it instead behaves exactly like
 *       mutexTryLockFromISR() when called from an interrupt.
 * @param mutex Pointer to the mutex to lock.
 * @param acquired Set to true if the mutex was acquired, false if it was already locked.
 * @return sErrorCompact_t structure containing error information if an error occurred.
 *         ERROR_MUTEX_ALREADY_LOCKED (with acquired = false) if the calling
 *         thread already holds it (pthread and Win32 backends).
 */
extern sErrorCompact_t mutexTryLock( sMutex_t * const mutex, bool * const acquired );

/**
 * @brief Unlocks a mutex. Safe to call from either thread or interrupt
 *        context (an interrupt that acquired a mutex via mutexTryLockFromISR()
 *        must still be able to release it).
 * @note Re-pends (via the rePendInterruptFunction supplied to initMutexDriver())
 *       every interrupt recorded as waiting on this mutex, then clears the list.
 *       On the pthread, Win32 and Zephyr backends only the holder can unlock:
 *       anyone else gets ERROR_MUTEX_NOT_OWNER and nothing changes.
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
