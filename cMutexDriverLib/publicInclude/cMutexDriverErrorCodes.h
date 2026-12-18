/** ***********************************************
 * @file cMutexDriverErrorCodes.h
 * @brief Error codes specific to the mutex driver, past the common error
 *        codes shared by every module (see commonTypes.h's eCommonErrorCodes_t).
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#include <stdint.h>
#include "commonTypes.h"
#ifndef C_MUTEX_DRIVER_ERROR_CODES_H
#define C_MUTEX_DRIVER_ERROR_CODES_H

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MUTEX_DRIVER_ERROR_CODES
#define MUTEX_DRIVER_ERROR_CODES
/**
 * @brief Mutex driver error codes. Starts at END_OF_COMMON_ERRORS so these
 *        never collide with the common error codes every module shares.
 */
typedef enum
{
    /** @brief mutexLock()/mutexTryLock() was called while IRQ_ENTER() has
     *         recorded that we're inside an interrupt. Those two block (or
     *         could be mistaken for something that should), and an interrupt
     *         can never be allowed to block -- use mutexTryLockFromISR() instead. */
    ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT = END_OF_COMMON_ERRORS,
    /** @brief mutexTryLockFromISR() was called while IRQ_ENTER() has not
     *         recorded any active interrupt -- there's no vector address to
     *         record as a waiter, so this is almost certainly a caller bug. */
    ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT,
    /** @brief A mutex already has MUTEX_MAX_ISR_WAITERS distinct interrupts
     *         recorded as waiting on it; this one couldn't be added. */
    ERROR_MUTEX_ISR_WAITER_LIST_FULL,
    /** @brief The calling thread already holds this mutex. Returned by
     *         mutexLock()/mutexTryLock() instead of locking it a second time,
     *         which would deadlock (pthread) or silently nest (Win32). */
    ERROR_MUTEX_ALREADY_LOCKED,
    /** @brief mutexLock() waited the whole timeoutMs and the mutex never
     *         came free. Only a real timeout -- any other failure of the
     *         wait is ERROR_MUTEX_NATIVE_CALL_FAILED. (Not returned when
     *         timeoutMs is 0, which waits forever.) */
    ERROR_MUTEX_PEND_TIMEOUT,
    /** @brief mutexInit() was called while IRQ_ENTER() has recorded that
     *         we're inside an interrupt -- initializing a mutex isn't
     *         something an ISR should be doing. */
    ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT,
    /** @brief mutexUnlock() was called by a thread that does not hold the
     *         mutex (or on a mutex that isn't locked at all). Nothing is
     *         released and no waiting interrupts are re-pended. Only the
     *         pthread, Win32 and Zephyr backends can detect this. */
    ERROR_MUTEX_NOT_OWNER,
    /** @brief The operating system's own mutex call failed for a reason other
     *         than the mutex being busy or a wait timing out -- e.g. Win32
     *         WAIT_FAILED (bad or closed handle), pthread EINVAL/EDEADLK/
     *         EAGAIN, or CreateMutex()/pthread_mutex_init() failing. Usually
     *         means a corrupted or torn-down mutex, or out of OS resources;
     *         retrying won't help. */
    ERROR_MUTEX_NATIVE_CALL_FAILED,
    /** @brief mutexDestroy() was called on a mutex that's locked -- even by
     *         the caller. Nothing is torn down and the mutex stays usable:
     *         unlock it first, then destroy it. */
    ERROR_MUTEX_DESTROY_WHILE_LOCKED,
    /** @brief mutexDestroy() was called from an interrupt handler. Nothing
     *         is torn down; tearing a mutex down isn't something an ISR
     *         should be doing (same rule as mutexInit()). */
    ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT,
    /** @brief Last mutex driver error code. Keep this pointing at the last
     *         entry above -- the error message table in cMutexDriver.c is
     *         sized from it. New codes go at the end so existing numbers
     *         (and old logs) keep their meaning. */
    LAST_MUTEX_DRIVER_ERROR_CODE = ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT
} eMutexDriverErrorCodes_t;
#endif // MUTEX_DRIVER_ERROR_CODES

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* C_MUTEX_DRIVER_ERROR_CODES_H */
