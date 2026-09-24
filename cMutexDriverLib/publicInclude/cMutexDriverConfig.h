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

/* sMutex_t is forced to this alignment (and, as a consequence, padded so its
 * size is a multiple of it too -- see cMutexDriverPub.h's comment on sMutex_t
 * for why). 32 matches the cache line size on most Cortex-M/A parts and x86,
 * which is the point: it keeps two mutex instances sitting in an array from
 * ever sharing a cache line and ping-ponging between cores/ISRs that each
 * hold a different one. */
#ifndef MUTEX_STRUCT_ALIGNMENT_BYTES
#define MUTEX_STRUCT_ALIGNMENT_BYTES                                          32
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
