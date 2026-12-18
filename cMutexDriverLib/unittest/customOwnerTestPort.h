/** ***********************************************
 * @file customOwnerTestPort.h (unit tests only)
 * @brief AG_PORT_HEADER for cMutexDriverCustomOwnerTest: the custom backend
 *        with MUTEX_CUSTOM_CURRENT_THREAD_ID defined, so its owner tracking
 *        is tested. The "scheduler" is the desktop's own threads, each given
 *        a small unique number by mutexTestCurrentThreadId().
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#ifndef CUSTOM_OWNER_TEST_PORT_H
#define CUSTOM_OWNER_TEST_PORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/** @brief Unique per thread, never UINTPTR_MAX. Defined in the test file. */
extern uintptr_t mutexTestCurrentThreadId( void );
#ifdef __cplusplus
}
#endif

/* Lets the test file know it's built with this port. */
#define MUTEX_CUSTOM_OWNER_TEST_PORT        1

#define MUTEX_CUSTOM_CURRENT_THREAD_ID()    ( mutexTestCurrentThreadId() )

#endif /* CUSTOM_OWNER_TEST_PORT_H */
