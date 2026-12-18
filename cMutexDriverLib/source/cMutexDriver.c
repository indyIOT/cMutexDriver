/** ***********************************************
 * @file cMutexDriver.c
 * @brief Source file for the mutex driver
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "commonMacros.h"
#include "commonTypes.h"
#include "cMutexDriverConfig.h"
#include "cMutexDriverPub.h"
#include "cMutexDriverVersion.h"
#include "cMutexDriver.h"
#ifdef __cplusplus
extern "C" {
#endif

/******************************** Type definitions ****************************/

/********************************Static functions Prototypes *************/
static uint16_t getModuleId( void );
static uint8_t const * getModuleVersionString( void );
static sCommonVersionStruct_t getModuleVersion( void );
static uint8_t const * getModuleName( void );
static bool isDriverInitialized( void );
static void tryAcquireNative( sMutex_t * const mutex, bool * const acquired );
static void markAcquired( sMutex_t * const mutex );
static bool isHeldByCaller( sMutex_t const * const mutex );


/******************************** Static Global Variables **********************/
static const uint8_t moduleName[] = "cMutexDriver";
#define MODULE_ID 64111

static sMutexDriverControlStruct_t mutexDriverControlStruct = {
    ._driverControl = {
        ._driverInfo = {
                        ._moduleName = moduleName,
                        ._moduleVersionString = MUTEX_DRIVER_VERSION_STRING,
                        ._moduleID = MODULE_ID,
                        ._moduleVersion = { ._major = MUTEX_DRIVER_VERSION_MAJOR,
                                            ._minor = MUTEX_DRIVER_VERSION_MINOR,
                                            ._patch = MUTEX_DRIVER_VERSION_PATCH,
                                            ._buildType = MUTEX_DRIVER_VERSION_BUILD_TYPE_ENUM
                        },
                        ._isInitialized = false
        },
        ._driverAccessors = {
                            .getModuleIdFunction = getModuleId,
                            .getModuleVersionStringFunction = getModuleVersionString,
                            .getModuleNameFunction = getModuleName,
                            .getModuleVersionFunction = getModuleVersion,
                            .isDriverInitializedFunction = isDriverInitialized },
    },
    .logMessageFunction = NULL,
    .createErrorFunction = NULL,
    .rePendInterruptFunction = NULL,
    .yieldFunction = NULL
};

/************************************Driver wide variables ********************/
sMutexDriverControlStruct_t * const THIS = &mutexDriverControlStruct;

/* Backing storage for IRQ_ENTER()/IRQ_EXIT() (declared in commonMacros.h).
 * Lives here rather than in cCommonMacros itself since cCommonMacros is a
 * header-only interface library with nowhere to put real storage, and
 * cMutexDriver is the module that actually needs to consult it. */
static uint32_t irqVectorStack[ IRQ_MAX_NESTING_DEPTH ];
static uint8_t irqStackDepth = 0U;

/** Error codes and their messages */
#if ( ( LOG_FULL_ERROR_MESSAGE == DEF_TRUE ) || ( ERROR_MESSAGE_FULL == DEF_TRUE ) )
#define  MUTEX_DRIVER_ERROR_COUNT  ( LAST_MUTEX_DRIVER_ERROR_CODE - END_OF_COMMON_ERRORS + 1U )
/* createMutexDriverErrorSafe() looks messages up by POSITION in this table
 * (errorCode - END_OF_COMMON_ERRORS), not by the _errorCode field. So there
 * must be exactly one entry per eMutexDriverErrorCodes_t value, in the same
 * order as the enum, followed by one catch-all entry for anything out of
 * range. The static assert below catches a missing or extra entry; the unit
 * tests check that every code gets its own message. */
static sErrorCodeMessagePair_t const mutexDriverErrorCodeMessagePairs[] =
{
    { ( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT - END_OF_COMMON_ERRORS ), "Mutex lock from interrupt context -- an interrupt can never block, use mutexTryLockFromISR()" },
    { ( ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT - END_OF_COMMON_ERRORS ), "mutexTryLockFromISR() called outside of an interrupt" },
    { ( ERROR_MUTEX_ISR_WAITER_LIST_FULL - END_OF_COMMON_ERRORS ), "Mutex already has MUTEX_MAX_ISR_WAITERS interrupts waiting on it" },
    { ( ERROR_MUTEX_ALREADY_LOCKED - END_OF_COMMON_ERRORS ), "Mutex already locked by the calling thread" },
    { ( ERROR_MUTEX_PEND_TIMEOUT - END_OF_COMMON_ERRORS ), "Mutex pend timeout" },
    { ( ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT - END_OF_COMMON_ERRORS ), "Mutex initialized from interrupt context" },
    { ( ERROR_MUTEX_NOT_OWNER - END_OF_COMMON_ERRORS ), "Mutex unlocked by a thread that does not hold it" },
    { MUTEX_DRIVER_ERROR_COUNT, "INVALID MUTEX ERROR." }
};
AG_STATIC_ASSERT( ( sizeof( mutexDriverErrorCodeMessagePairs ) / sizeof( mutexDriverErrorCodeMessagePairs[0] ) ) == ( MUTEX_DRIVER_ERROR_COUNT + 1U ),
                  "mutexDriverErrorCodeMessagePairs needs one entry per mutex error code plus the catch-all" );
#endif
/**************************** HELPER MACROS ************************************/

/****************************** Function implementations ***************/

/**
 * @brief Records entry into an interrupt handler. See commonMacros.h.
 */
void irqEnter( uint32_t const vectorAddress )
{
    if( irqStackDepth < IRQ_MAX_NESTING_DEPTH )
    {
        irqVectorStack[ irqStackDepth ] = vectorAddress;
    }
    /* Past IRQ_MAX_NESTING_DEPTH we stop recording *which* vector fired, but
       still count the nesting level so irqExit()'s matching pop, and
       irqNestingDepth()'s "are we in an interrupt at all" check, stay correct. */
    irqStackDepth++;
}

/**
 * @brief Records exit from the innermost active interrupt handler. See commonMacros.h.
 */
void irqExit( void )
{
    if( irqStackDepth > 0U )
    {
        irqStackDepth--;
    }
}

/**
 * @brief Returns the current interrupt nesting depth. See commonMacros.h.
 */
uint8_t irqNestingDepth( void )
{
    return ( irqStackDepth );
}

/**
 * @brief Returns the vector address of the innermost active interrupt. See commonMacros.h.
 */
bool irqCurrentVector( uint32_t * const vectorAddress )
{
    bool retValue = false;

    if( ( vectorAddress != NULL ) && ( irqStackDepth > 0U ) && ( irqStackDepth <= IRQ_MAX_NESTING_DEPTH ) )
    {
        *vectorAddress = irqVectorStack[ irqStackDepth - 1U ];
        retValue = true;
    }

    return ( retValue );
}

/**
 * @brief Creates an sErrorCompact_t, going through the registered create-error
 *        callback if the driver has been initialized, or filling the struct
 *        directly if it has not.
 * @note This exists so CREATE_ERROR is safe to use even when the driver was
 *       never initialized -- calling straight through THIS->createErrorFunction
 *       in that state would dereference a null function pointer.
 */
sErrorCompact_t createMutexDriverErrorSafe( uint16_t errorCode,
                                            uint16_t fileModuleEnum,
                                            uint16_t lineNumber,
                                            uint8_t const * const errorMessage,
                                            uint8_t const * const callerModuleName )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    uint8_t const * errorMessageToUse = NULL;
    if( THIS->createErrorFunction != NULL )
    {
        if( errorMessage != NULL )
        {
#if ( ( LOG_FULL_ERROR_MESSAGE == DEF_TRUE ) || ( ERROR_MESSAGE_FULL == DEF_TRUE ) )
            errorMessageToUse = errorMessage;
#endif
        }        
#if ( ( LOG_FULL_ERROR_MESSAGE == DEF_TRUE ) || ( ERROR_MESSAGE_FULL == DEF_TRUE ) )
        else
        {
            if( errorCode >= END_OF_COMMON_ERRORS )
            {
                uint16_t errorIndex = errorCode - END_OF_COMMON_ERRORS;
                if( errorIndex < MUTEX_DRIVER_ERROR_COUNT )
                {
                    errorMessageToUse = (uint8_t const *)mutexDriverErrorCodeMessagePairs[ errorIndex ]._errorMessage;
                }
                else
                {
                    errorMessageToUse = (uint8_t const *)mutexDriverErrorCodeMessagePairs[ MUTEX_DRIVER_ERROR_COUNT ]._errorMessage;
                }
            }
        }
#endif
        retValue = THIS->createErrorFunction( errorCode, fileModuleEnum, lineNumber, false, errorMessageToUse, callerModuleName );
    }
    else
    {
        /* Driver isn't initialized (or createErrorFunction was never set), so
           there is no registered callback to call through -- fill the struct
           directly instead of dereferencing a null function pointer. */
        retValue._errorCode = errorCode;
        retValue._fileModuleEnum = fileModuleEnum;
        retValue._lineNumber = lineNumber;
        retValue._flags = 0;
    }

    return ( retValue );
}

/**
 * @brief Function to initialize the mutex driver. This should be called before any other functions are used.
 * @param createErrorCallback Pointer to a function for creating errors for the mutex driver.
 * @param logCallback Pointer to a function for logging messages for the mutex driver.
 * @param rePendInterruptFunction Pointer to a function that re-pends an interrupt by vector address. May be NULL.
 * @param yieldFunction Pointer to a function that yields to another thread (MUTEX_BACKEND_CUSTOM only). May be NULL.
 * @return sErrorCompact_t structure containing the error information if an error occurred.
 */
sErrorCompact_t initMutexDriver( createErrorCallback_t createErrorCallback,
                                 logCallback_t logCallback,
                                 rePendInterruptFunctionPtr_t rePendInterruptFunction,
                                 yieldFunctionPtr_t yieldFunction )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;

    if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        if( createErrorCallback == NULL )
        {
            retValue = CREATE_ERROR( ERROR_NULL_POINTER,
                                     NULL);
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
            if( logCallback != NULL )
            {
                (void)logCallback( THIS->_driverControl._driverInfo._moduleID,
                                   __LINE__,
                                   LOGGING_TYPE_CRITICAL,
                                   "Mutex Driver Initialization Failed: Create Error Callback function pointer is NULL." );
            }
#endif
        }
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
        else if( logCallback == NULL )
        {

            retValue = CREATE_ERROR( ERROR_NULL_POINTER,
                                     NULL );
        }
#endif
        else
        {
            THIS->createErrorFunction = createErrorCallback;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
            THIS->logMessageFunction = logCallback;
#endif
            THIS->rePendInterruptFunction = rePendInterruptFunction; /* NULL allowed -- e.g. a desktop build with no ISRs */
            THIS->yieldFunction = yieldFunction;                     /* NULL allowed -- only MUTEX_BACKEND_CUSTOM uses it */
            THIS->_driverControl._driverInfo._isInitialized = true;
        }
    }
    else
    {
        retValue = CREATE_ERROR( ERROR_ALREADY_INITIALIZED, NULL );
    }

    return ( retValue );
}

#ifdef UNIT_TESTS
/**
 * @brief Test-only hook that resets the mutex driver back to an uninitialized state.
 * @note Compiled only when UNIT_TESTS is defined. See cMutexDriverPub.h.
 */
void resetMutexDriverForTest( void )
{
    THIS->_driverControl._driverInfo._isInitialized = false;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
    THIS->logMessageFunction = NULL;
#endif
    THIS->createErrorFunction = NULL;
    THIS->rePendInterruptFunction = NULL;
    THIS->yieldFunction = NULL;
    irqStackDepth = 0U;
}
#endif

/**
 * @brief Function to get the mutex driver information.
 */
sCommonDriverAccessorStruct_t const * const getMutexDriverInfoAccessors( void )
{
    return (sCommonDriverAccessorStruct_t const * const)( &THIS->_driverControl._driverAccessors );
}

/**
 * @brief Initializes a mutex. Call once per sMutex_t before it's used.
 */
sErrorCompact_t mutexInit( sMutex_t * const mutex )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    uint8_t i = 0U;

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( irqNestingDepth() > 0U )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        (void)pthread_mutex_init( &mutex->nativeHandle, NULL );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        /* Unlike InitializeCriticalSection(), CreateMutex() can genuinely
           fail (out of kernel handles, etc.), so this backend has a real
           error path other backends don't. */
        mutex->nativeHandle = CreateMutex( NULL, FALSE, NULL );
        if( mutex->nativeHandle == NULL )
        {
            retValue = CREATE_ERROR( ERROR_INVALID_STATE, NULL);
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        (void)k_mutex_init( &mutex->nativeHandle );
#endif
        /* MUTEX_BACKEND_CUSTOM: nothing native to initialize -- 'locked' below is the whole primitive. */

        if( retValue._errorCode == ERROR_NONE )
        {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
            mutex->ownerThreadId = 0U;
#endif
            mutex->locked = false;
            mutex->isrWaiterCount = 0U;
            for( i = 0U; i < MUTEX_MAX_ISR_WAITERS; i++ )
            {
                mutex->isrWaiters[i].vectorAddress = 0U;
                mutex->isrWaiters[i].valid = false;
            }
        }
    }

    return ( retValue );
}

/**
 * @brief Tears down a mutex.
 */
sErrorCompact_t mutexDestroy( sMutex_t * const mutex )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        (void)pthread_mutex_destroy( &mutex->nativeHandle );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        if( mutex->nativeHandle != NULL )
        {
            (void)CloseHandle( mutex->nativeHandle );
            mutex->nativeHandle = NULL;
        }
#endif
        /* MUTEX_BACKEND_ZEPHYR/MUTEX_BACKEND_CUSTOM: nothing native to tear down. */

        mutex->locked = false;
    }

    return ( retValue );
}

/**
 * @brief Attempts a single non-blocking native acquire, syncing mutex->locked on success.
 * @note Shared by mutexTryLock() and mutexTryLockFromISR() so the four backend
 *       codepaths only need to be written (and kept correct) once.
 */
static void tryAcquireNative( sMutex_t * const mutex, bool * const acquired )
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    *acquired = ( pthread_mutex_trylock( &mutex->nativeHandle ) == 0 );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    {
        DWORD const waitResult = WaitForSingleObject( mutex->nativeHandle, 0U );

        /* WAIT_ABANDONED means the previous holder's thread exited without
           unlocking. Windows still hands ownership to us in that case, so it
           counts as acquired -- treating it as a failure would leave us
           holding a mutex nobody ever releases. */
        *acquired = ( ( waitResult == WAIT_OBJECT_0 ) || ( waitResult == WAIT_ABANDONED ) );
    }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    *acquired = ( k_mutex_lock( &mutex->nativeHandle, K_NO_WAIT ) == 0 );
#else /* MUTEX_BACKEND_CUSTOM */
    *acquired = false;
    CRITICAL_ENTER();
    if( mutex->locked == false )
    {
        mutex->locked = true;
        *acquired = true;
    }
    CRITICAL_EXIT();
#endif

    if( *acquired == true )
    {
        markAcquired( mutex );
    }
}

/**
 * @brief Locks a mutex, blocking the calling thread until it's available or
 *        timeoutMs elapses (0 means block indefinitely).
 */
sErrorCompact_t mutexLock( sMutex_t * const mutex, uint32_t const timeoutMs )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    bool acquired = false;

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( irqNestingDepth() > 0U )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else if( isHeldByCaller( mutex ) == true )
    {
        /* Locking again would deadlock forever (pthread) or quietly nest
           (Win32) -- report it instead. */
        retValue = CREATE_ERROR( ERROR_MUTEX_ALREADY_LOCKED, NULL );
    }
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        if( timeoutMs == 0U )
        {
            acquired = ( pthread_mutex_lock( &mutex->nativeHandle ) == 0 );
        }
        else
        {
            /* pthread_mutex_timedlock() takes an *absolute* deadline, not a
               relative duration, so build one from the current wall clock. */
            struct timespec deadline;
            long nanosecondsToAdd = 0L;

            (void)clock_gettime( CLOCK_REALTIME, &deadline );
            deadline.tv_sec += (time_t)( timeoutMs / 1000U );
            nanosecondsToAdd = (long)( timeoutMs % 1000U ) * 1000000L;
            deadline.tv_nsec += nanosecondsToAdd;
            if( deadline.tv_nsec >= 1000000000L )
            {
                deadline.tv_sec += 1;
                deadline.tv_nsec -= 1000000000L;
            }

            acquired = ( pthread_mutex_timedlock( &mutex->nativeHandle, &deadline ) == 0 );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        {
            DWORD const waitMs = ( timeoutMs == 0U ) ? INFINITE : (DWORD)timeoutMs;
            DWORD const waitResult = WaitForSingleObject( mutex->nativeHandle, waitMs );

            /* WAIT_ABANDONED still gives us ownership -- see tryAcquireNative(). */
            acquired = ( ( waitResult == WAIT_OBJECT_0 ) || ( waitResult == WAIT_ABANDONED ) );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        {
            k_timeout_t const waitFor = ( timeoutMs == 0U ) ? K_FOREVER : K_MSEC( timeoutMs );

            acquired = ( k_mutex_lock( &mutex->nativeHandle, waitFor ) == 0 );
        }
#else /* MUTEX_BACKEND_CUSTOM */
        tryAcquireNative( mutex, &acquired );
        if( timeoutMs == 0U )
        {
            /* 0 means wait forever, so keep trying until we get it. Give
               the scheduler a turn between tries when there is one, so
               whoever holds the mutex gets to run and release it. */
            while( acquired == false )
            {
                if( THIS->yieldFunction != NULL )
                {
                    THIS->yieldFunction( 0U );
                }
                tryAcquireNative( mutex, &acquired );
            }
        }
        else if( ( acquired == false ) && ( THIS->yieldFunction != NULL ) )
        {
            /* No wake-on-unlock notification exists for this backend by
               design (see yieldFunctionPtr_t's doc comment) -- yieldFunction
               is trusted to actually wait against the scheduler's own clock
               for up to timeoutMs, since cMutexDriver has no portable clock
               source of its own to enforce that with. One more check
               afterward is all that's left to do here. */
            THIS->yieldFunction( timeoutMs );
            tryAcquireNative( mutex, &acquired );
        }
        else
        {
            /* Busy, a timeout was given, and there's no way to wait for it:
               fall through and report the timeout right away. */
        }
#endif

        if( acquired == true )
        {
            markAcquired( mutex );
        }
        else
        {
            retValue = CREATE_ERROR( ERROR_TIMEOUT, NULL );
        }
    }

    return ( retValue );
}

/**
 * @brief Attempts to lock a mutex without blocking.
 */
sErrorCompact_t mutexTryLock( sMutex_t * const mutex, bool * const acquired )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;

    if( ( mutex == NULL ) || ( acquired == NULL ) )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( irqNestingDepth() > 0U )
    {
#if ( MUTEX_ALLOW_TRY_LOCK_FROM_ISR == DEF_TRUE )
        /* Configured to allow this: behave exactly as if the ISR had called
           mutexTryLockFromISR() itself, so a busy mutex still records this
           interrupt as a waiter and re-pends it on unlock. */
        retValue = mutexTryLockFromISR( mutex, acquired );
#else
        *acquired = false;
        retValue = CREATE_ERROR( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT,
                                 NULL );
#endif
    }
    else if( isHeldByCaller( mutex ) == true )
    {
        /* Same reasoning as mutexLock() -- don't nest on Win32. */
        *acquired = false;
        retValue = CREATE_ERROR( ERROR_MUTEX_ALREADY_LOCKED, NULL );
    }
    else
    {
        tryAcquireNative( mutex, acquired );
    }

    return ( retValue );
}

/**
 * @brief Unlocks a mutex and re-pends any interrupts recorded as waiting on it.
 */
sErrorCompact_t mutexUnlock( sMutex_t * const mutex )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    uint8_t i = 0U;

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
#if ( ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD ) || ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 ) )
    else if( isHeldByCaller( mutex ) == false )
    {
        /* Not ours to release. Checked here, before touching anything,
           because the native unlock call would refuse anyway (Win32) or
           be undefined behavior (pthread) -- and before this check existed
           we cleared 'locked' and re-pended the ISR waiters regardless. */
        retValue = CREATE_ERROR( ERROR_MUTEX_NOT_OWNER, NULL );
    }
#endif
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        /* Clear our bookkeeping *before* releasing: the moment the native
           unlock happens another thread can grab the mutex and set these
           itself, and we must not overwrite that afterward. */
        mutex->locked = false;
        if( pthread_mutex_unlock( &mutex->nativeHandle ) != 0 )
        {
            mutex->locked = true;
            retValue = CREATE_ERROR( ERROR_INVALID_STATE, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        /* Same ordering reason as the pthread branch above. */
        mutex->locked = false;
        mutex->ownerThreadId = 0U;
        if( ReleaseMutex( mutex->nativeHandle ) == FALSE )
        {
            mutex->ownerThreadId = GetCurrentThreadId();
            mutex->locked = true;
            retValue = CREATE_ERROR( ERROR_INVALID_STATE, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        /* k_mutex tracks its own owner and returns -EPERM for anyone else. */
        if( k_mutex_unlock( &mutex->nativeHandle ) == 0 )
        {
            mutex->locked = false;
        }
        else
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NOT_OWNER, NULL );
        }
#else /* MUTEX_BACKEND_CUSTOM */
        CRITICAL_ENTER();
        mutex->locked = false;
        CRITICAL_EXIT();
#endif

        /* Only wake the waiting interrupts if the mutex was really released. */
        if( retValue._errorCode == ERROR_NONE )
        {
            for( i = 0U; i < mutex->isrWaiterCount; i++ )
            {
                if( ( mutex->isrWaiters[i].valid == true ) && ( THIS->rePendInterruptFunction != NULL ) )
                {
                    THIS->rePendInterruptFunction( mutex->isrWaiters[i].vectorAddress );
                }
                mutex->isrWaiters[i].valid = false;
                mutex->isrWaiters[i].vectorAddress = 0U;
            }
            mutex->isrWaiterCount = 0U;
        }
    }

    return ( retValue );
}

/**
 * @brief Reports whether a mutex is currently locked.
 */
sErrorCompact_t mutexIsLocked( sMutex_t const * const mutex, bool * const isLocked )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;

    if( ( mutex == NULL ) || ( isLocked == NULL ) )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else
    {
        *isLocked = mutex->locked;
    }

    return ( retValue );
}

/**
 * @brief Attempts to lock a mutex from an interrupt handler. Never blocks.
 */
sErrorCompact_t mutexTryLockFromISR( sMutex_t * const mutex, bool * const acquired )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    uint32_t vectorAddress = 0U;
    uint8_t slot = 0U;
    bool duplicateFound = false;

    if( ( mutex == NULL ) || ( acquired == NULL ) )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( irqCurrentVector( &vectorAddress ) == false )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else
    {
        if( isHeldByCaller( mutex ) == true )
        {
            /* The interrupt landed on top of the very thread that holds the
               mutex (only possible where ISRs are simulated on a thread, e.g.
               desktop builds). For an interrupt, that means "busy": it must
               not nest into a lock the code it interrupted is in the middle
               of using. */
            *acquired = false;
        }
        else
        {
            tryAcquireNative( mutex, acquired );
        }

        if( *acquired == false )
        {
            /* Already recorded? An ISR that keeps re-firing and re-trying
               shouldn't pile up duplicate entries for itself. */
            for( slot = 0U; slot < mutex->isrWaiterCount; slot++ )
            {
                if( ( mutex->isrWaiters[slot].valid == true ) &&
                    ( mutex->isrWaiters[slot].vectorAddress == vectorAddress ) )
                {
                    duplicateFound = true;
                }
            }

            if( duplicateFound == false )
            {
                if( mutex->isrWaiterCount < MUTEX_MAX_ISR_WAITERS )
                {
                    mutex->isrWaiters[ mutex->isrWaiterCount ].vectorAddress = vectorAddress;
                    mutex->isrWaiters[ mutex->isrWaiterCount ].valid = true;
                    mutex->isrWaiterCount++;
                }
                else
                {
                    retValue = CREATE_ERROR( ERROR_MUTEX_ISR_WAITER_LIST_FULL,
                                             NULL );
                }
            }
        }
    }

    return ( retValue );
}

/************************ Static Function Implementations ***************/
/**
 * @brief Records that the calling thread now holds the mutex.
 * @param mutex Pointer to the mutex that was just acquired.
 * @note The owner is written *before* 'locked' is set. isHeldByCaller() reads
 *       them in the opposite order, so another thread can never see
 *       'locked' == true paired with a stale owner left over from a previous
 *       holder. Both fields are volatile so the compiler keeps that order.
 */
static void markAcquired( sMutex_t * const mutex )
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    mutex->ownerThread = pthread_self();
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    mutex->ownerThreadId = GetCurrentThreadId();
#endif
    /* MUTEX_BACKEND_ZEPHYR/MUTEX_BACKEND_CUSTOM: no owner tracked. */
    mutex->locked = true;
}

/**
 * @brief Reports whether the calling thread is the one holding the mutex.
 * @param mutex Pointer to the mutex to check.
 * @return true if the mutex is locked and the caller holds it. Always false on
 *         MUTEX_BACKEND_ZEPHYR and MUTEX_BACKEND_CUSTOM, which don't track an
 *         owner here.
 */
static bool isHeldByCaller( sMutex_t const * const mutex )
{
    bool retValue = false;

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    retValue = ( ( mutex->locked == true ) && ( pthread_equal( mutex->ownerThread, pthread_self() ) != 0 ) );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    retValue = ( ( mutex->locked == true ) && ( mutex->ownerThreadId == GetCurrentThreadId() ) );
#else
    (void)mutex;
#endif

    return ( retValue );
}

/**
 * @brief Function to get the module ID of the mutex driver.
 */
static uint16_t getModuleId( void )
{
    return ( THIS->_driverControl._driverInfo._moduleID );
}

/**
 * @brief Function to get the module version string of the mutex driver.
 */
static uint8_t const * getModuleVersionString( void )
{
    return ( THIS->_driverControl._driverInfo._moduleVersionString );
}

/**
 * @brief Function to get the module version of the mutex driver.
 */
static sCommonVersionStruct_t getModuleVersion( void )
{
    return ( THIS->_driverControl._driverInfo._moduleVersion );
}

/**
 * @brief Function to get the module name of the mutex driver.
 */
static uint8_t const * getModuleName( void )
{
    return ( THIS->_driverControl._driverInfo._moduleName );
}

/**
 * @brief Function to check if the mutex driver is initialized.
 */
static bool isDriverInitialized( void )
{
    return ( THIS->_driverControl._driverInfo._isInitialized );
}
#ifdef __cplusplus
}  /* extern "C" */
#endif
