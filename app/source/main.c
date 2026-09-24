/** **************************************************************
 * @file: main.c
 * @brief Main entry point of the test application.
 * @author Anthony Garza
 * @copyright Copyright 2023 All Rights Reserved.
****************************************************************/

#include <stdio.h>
#include <stdarg.h>
#include "commonMacros.h"
#include "cMutexDriverPub.h"

#define FAKE_UART_IRQ_VECTOR 42U

static bool gRePendRequested = false;

static sErrorCompact_t fakeLogCallback( uint16_t moduleId,
                                        uint16_t line,
                                        eLoggingType_t type,
                                        const char *message, ... )
{
    char buffer[256];

    va_list args;
    va_start( args, message );
    vsnprintf( buffer, sizeof( buffer ), message, args );
    va_end( args );

    printf( "[Module %u, Line %u, Type %u] %s\n", moduleId, line, type, buffer );

    sErrorCompact_t retValue = { 0 };
    return retValue;
}

static sErrorCompact_t fakeCreateErrorCallback( uint16_t errorCode,
                                                uint16_t fileModuleEnum,
                                                uint16_t lineNumber,
                                                bool autoStoreError,
                                                uint8_t const * const errorMessage,
                                                uint8_t const * const moduleName )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    printf( "Error Code: %u  Module: %u  Line: %u  Message: %s\n",
           (unsigned int)errorCode, (unsigned int)fileModuleEnum, (unsigned int)lineNumber,
           ( errorMessage ? (const char *)errorMessage : "NULL" ) );
    (void)autoStoreError;
    (void)moduleName;
    return retValue;
}

/**
 * @brief Fake re-pend hook. A real target wires this to NVIC_SetPendingIRQ()
 *        (or the Zephyr/custom-scheduler equivalent) so the interrupt that
 *        lost the race for a mutex gets another shot once it frees up.
 */
static void fakeRePendInterrupt( uint32_t const vectorAddress )
{
    printf( "Re-pending interrupt vector %u\n", (unsigned int)vectorAddress );
    gRePendRequested = true;
}

/**
 * @brief Program Main entry for testing libraries.
 *
 * @return int
 */
int main( void )
{
    int retValue = ERROR_NONE;
    sMutex_t resourceLock;
    bool acquired = false;
    bool isLocked = false;
    sErrorCompact_t errorInfo = initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                                 (logCallback_t)&fakeLogCallback,
                                                 &fakeRePendInterrupt,
                                                 NULL );

    (void)mutexInit( &resourceLock );

    /* Thread context: lock, check, unlock. */
    (void)mutexLock( &resourceLock, 0U );
    (void)mutexIsLocked( &resourceLock, &isLocked );
    printf( "After mutexLock: locked=%s\n", isLocked ? "true" : "false" );
    (void)mutexUnlock( &resourceLock );

    /* Interrupt context: acquire the now-free mutex from a "simulated" ISR. */
    IRQ_ENTER( FAKE_UART_IRQ_VECTOR );
    (void)mutexTryLockFromISR( &resourceLock, &acquired );
    printf( "ISR try-lock on free mutex: acquired=%s\n", acquired ? "true" : "false" );
    (void)mutexUnlock( &resourceLock ); /* an ISR that acquires must be able to release too */
    IRQ_EXIT();

    /* NOTE: this app is single-threaded, so it can't honestly demonstrate the
       "thread holds it, interrupt loses the race, gets re-pent on release"
       flow above -- that needs the thread and the interrupt to genuinely be
       different execution contexts. Calling mutexLock() and then
       mutexTryLockFromISR() back-to-back from this same thread would just
       succeed on backends whose native primitive is recursive per-thread
       (Win32's CRITICAL_SECTION, most pthread configurations), which would
       print a "win" that doesn't mean what it looks like it means. See
       cMutexDriverTest.cpp's LockHolder-based tests (BusyMutexRecordsIsrWaiterAndUnlockRePends,
       etc.) for that scenario exercised correctly with a real second thread. */

    (void)mutexDestroy( &resourceLock );

    return( retValue );
}
