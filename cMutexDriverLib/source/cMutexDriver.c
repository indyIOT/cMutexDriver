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
#include <errno.h>
#include "commonMacros.h"
#include "commonTypes.h"
#include "cMutexDriverConfig.h"
#include "cMutexDriverPub.h"
#include "cMutexDriverVersion.h"
#if ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
/* Before cMutexDriver.h, whose NO_ERROR is only a fallback (#ifndef) for
   winerror.h's identical one. */
#include "cMutexDriverWindows.h"
/* sMutex_t stores these as plain C types so the public header needn't
   include <windows.h> -- make sure they really are the same size. */
AG_STATIC_ASSERT( sizeof( HANDLE ) == sizeof( void * ), "sMutex_t.nativeHandle must be able to hold a HANDLE" );
AG_STATIC_ASSERT( sizeof( DWORD ) == sizeof( uint32_t ), "sMutex_t.ownerThreadId must be able to hold a DWORD" );
#endif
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
static bool tryAcquireNative( sMutex_t * const mutex, bool * const acquired );
static void markAcquired( sMutex_t * const mutex );
static bool isHeldByCaller( sMutex_t const * const mutex );
static bool inInterruptContext( void );


/******************************** Static Global Variables **********************/
static const uint8_t moduleName[] = "cMutexDriver";
#define MODULE_ID 64111

static sMutexDriverControlStruct_t mutexDriverControlStruct = {
    ._driverControl = {
        ._driverInfo = {
                        ._moduleName = moduleName,
                        ._moduleVersionString = (uint8_t const *)MUTEX_DRIVER_VERSION_STRING,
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
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
    .logMessageFunction = NULL,
#endif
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
/* One depth counter and one vector stack per core: interrupts nest per core,
 * and each core only ever touches its own row. On desktop builds the whole
 * tracker is per thread instead (IRQ_TRACKER_PER_THREAD), because simulated
 * interrupts run on ordinary threads -- see commonMacros.h.
 * volatile: written by interrupt handlers and read by the code they
 * interrupted, so every access must really go to memory. */
#if ( IRQ_TRACKER_PER_THREAD == DEF_TRUE )
#define IRQ_TRACKER_STORAGE                 AG_THREAD_LOCAL
#else
#define IRQ_TRACKER_STORAGE
#endif
static IRQ_TRACKER_STORAGE volatile uint32_t irqVectorStack[ IRQ_TRACKER_CORE_COUNT ][ IRQ_MAX_NESTING_DEPTH ];
static IRQ_TRACKER_STORAGE volatile uint8_t irqStackDepth[ IRQ_TRACKER_CORE_COUNT ];

/*============================ Logging (MUTEX_LOGGING_ENABLED) ===============
 * Only failures worth a developer's attention are logged, and only from the
 * failure path: on success MUTEX_LOG_FAILURE is a single compare. With
 * MUTEX_LOGGING_ENABLED off it compiles to nothing -- no call, no strings, no
 * state. Three safety rules, all in mutexLogInternal():
 *   - never from an interrupt (a log callback may block or print),
 *   - never recursively (a log callback that itself locks a mutex can't loop
 *     back in here),
 *   - best effort: a log another thread is making at that moment is skipped.
 *============================================================================*/
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
static void mutexLogInternal( uint16_t const lineNumber,
                              eLoggingType_t const type,
                              char const * const operation,
                              char const * const what,
                              uint32_t const value );
static void mutexLogFailureInternal( uint16_t const errorCode,
                                     uint16_t const lineNumber,
                                     char const * const operation );
#define MUTEX_LOG_FAILURE( result, operation )                                          \
    do                                                                                  \
    {                                                                                   \
        if( ( result )._errorCode != ERROR_NONE )                                       \
        {                                                                               \
            mutexLogFailureInternal( ( result )._errorCode, (uint16_t)__LINE__, ( operation ) ); \
        }                                                                               \
    } while( 0 )

/* Interrupts that found a waiter list full and so will never be re-pended.
   Counted in the interrupt (which can't log) and logged by the next unlock
   made from a thread. Only touched under the waiter list guard. */
static uint32_t droppedIsrWaiters = 0U;
#else
#define MUTEX_LOG_FAILURE( result, operation )      ( (void)0 )
#endif

/* What mutexInit() writes to sMutex_t.initMarker, and every other call
 * checks for. Any value but 0 would do; this one is unlikely in garbage. */
#define MUTEX_INIT_MARKER                   0xA55AU

/* Whether this build knows which thread holds a mutex. The custom backend
 * only does if the scheduler hook is defined (see cMutexDriverConfig.h). */
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD ) || ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 ) || \
    ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR ) || \
    ( ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID ) )
#define MUTEX_TRACKS_OWNER                  DEF_TRUE
#else
#define MUTEX_TRACKS_OWNER                  DEF_FALSE
#endif

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
/* One of these per thread; its address is that thread's owner token. Never
 * 0, and unique among running threads. */
static AG_THREAD_LOCAL char mutexThreadToken;
#define MUTEX_PTHREAD_CALLER_TOKEN()        ( (uintptr_t)&mutexThreadToken )
#endif

#if ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
/* Owner value for "an interrupt holds it" -- distinct from NULL ("nobody"),
 * so the owner field alone says who holds it. Never a real thread. */
#define MUTEX_ZEPHYR_OWNER_INTERRUPT        ( (k_tid_t)UINTPTR_MAX )
#define MUTEX_ZEPHYR_CALLER_ID()            ( ( k_is_in_isr() == true ) ? MUTEX_ZEPHYR_OWNER_INTERRUPT : k_current_get() )
#endif

#if ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
/* Owner value for "an interrupt holds it" -- never a thread ID (see the
 * hook's rules; 0 is "nobody"). Picked fresh on every call so it's right
 * for whoever asks. */
#define MUTEX_OWNER_INTERRUPT               UINTPTR_MAX
#define MUTEX_CUSTOM_CALLER_ID()            ( ( inInterruptContext() == true ) ? MUTEX_OWNER_INTERRUPT : (uintptr_t)MUTEX_CUSTOM_CURRENT_THREAD_ID() )
#endif

/* Guard for every mutex's ISR waiter list (isrWaiters/isrWaiterCount).
 * Interrupts add to the list (mutexTryLockFromISR) while a thread empties it
 * (mutexUnlock), so each of those must be one step the other can't land in
 * the middle of. One guard is shared by all mutexes: each hold is a handful
 * of instructions, so there's nothing to gain from one per mutex, and it
 * keeps sMutex_t's size unchanged.
 *   - Real targets (Zephyr, custom): a critical section. An ISR can't be
 *     interrupted by a thread, and the critical section also keeps nested
 *     ISRs out of each other's way.
 *   - Desktop (pthread, Win32): interrupts are simulated by other threads,
 *     and a critical section does nothing there, so use a real lock. Never
 *     held while calling out (re-pend), so a simulated ISR run from inside
 *     the re-pend callback can take it. */
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
static pthread_mutex_t waiterListLock = PTHREAD_MUTEX_INITIALIZER;
#define WAITER_LIST_STATE_T                 int
#define WAITER_LIST_LOCK( S )               ( (S) = pthread_mutex_lock( &waiterListLock ) )
#define WAITER_LIST_UNLOCK( S )             ( (void)(S), (void)pthread_mutex_unlock( &waiterListLock ) )
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
static SRWLOCK waiterListLock = SRWLOCK_INIT;
#define WAITER_LIST_STATE_T                 int
#define WAITER_LIST_LOCK( S )               ( (S) = 0, AcquireSRWLockExclusive( &waiterListLock ) )
#define WAITER_LIST_UNLOCK( S )             ( (void)(S), ReleaseSRWLockExclusive( &waiterListLock ) )
#else /* MUTEX_BACKEND_ZEPHYR, MUTEX_BACKEND_CUSTOM */
#define WAITER_LIST_STATE_T                 CRITICAL_STATE_T
#define WAITER_LIST_LOCK( S )               CRITICAL_ENTER( S )
#define WAITER_LIST_UNLOCK( S )             CRITICAL_EXIT( S )
#endif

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
    { ( ERROR_MUTEX_NATIVE_CALL_FAILED - END_OF_COMMON_ERRORS ), "Mutex OS call failed (not busy, not a timeout) -- bad or torn-down handle, or out of resources" },
    { ( ERROR_MUTEX_DESTROY_WHILE_LOCKED - END_OF_COMMON_ERRORS ), "Mutex destroyed while locked -- unlock it first; nothing was torn down" },
    { ( ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT - END_OF_COMMON_ERRORS ), "Mutex destroyed from interrupt context; nothing was torn down" },
    { MUTEX_DRIVER_ERROR_COUNT, "INVALID MUTEX ERROR." }
};
AG_STATIC_ASSERT( ( sizeof( mutexDriverErrorCodeMessagePairs ) / sizeof( mutexDriverErrorCodeMessagePairs[0] ) ) == ( MUTEX_DRIVER_ERROR_COUNT + 1U ),
                  "mutexDriverErrorCodeMessagePairs needs one entry per mutex error code plus the catch-all" );
#endif
/**************************** HELPER MACROS ************************************/

/****************************** Function implementations ***************/

/**
 * @brief Which row of the tracker the caller's core uses.
 * @note An out-of-range IRQ_TRACKER_CURRENT_CORE() is a configuration
 *       mistake; using row 0 for it keeps every access inside the array
 *       (no stray write, no fault) at the cost of sharing core 0's row.
 */
static uint8_t irqTrackerCore( void )
{
    uint32_t const core = (uint32_t)( IRQ_TRACKER_CURRENT_CORE() );

    return ( ( core < IRQ_TRACKER_CORE_COUNT ) ? (uint8_t)core : 0U );
}

/* On more than one core, a *thread* reading its core's row could be moved
 * to another core between finding its row and reading it, and then read the
 * other core's state. Holding a critical section for those few instructions
 * stops it moving. Interrupt handlers never move, and with one core there's
 * nowhere to move to, so then this costs nothing. */
#if ( IRQ_TRACKER_CORE_COUNT > 1 )
#define IRQ_TRACKER_READ_STATE_T            CRITICAL_STATE_T
#define IRQ_TRACKER_READ_BEGIN( S )         CRITICAL_ENTER( S )
#define IRQ_TRACKER_READ_END( S )           CRITICAL_EXIT( S )
#else
#define IRQ_TRACKER_READ_STATE_T            uint8_t
#define IRQ_TRACKER_READ_BEGIN( S )         ( (S) = 0U )
#define IRQ_TRACKER_READ_END( S )           ( (void)(S) )
#endif

/**
 * @brief Records entry into an interrupt handler. See commonMacros.h.
 * @note Increments the depth *first*, then stores the vector in the slot
 *       just claimed. A nested interrupt that lands between the two sees the
 *       new depth, uses the slot above ours, and puts the depth back before
 *       we resume -- so it can never overwrite our vector. (Storing first,
 *       as this used to, let a nested interrupt write the same slot.)
 */
void irqEnter( uint32_t const vectorAddress )
{
    uint8_t const core = irqTrackerCore();
    uint8_t depth = 0U;

    /* Saturate instead of wrapping: wrapping to 0 would make every caller
       think it's no longer in an interrupt. (255 nested interrupts can't
       happen on real hardware; this is just never-wrong arithmetic.) */
    if( irqStackDepth[ core ] < UINT8_MAX )
    {
        irqStackDepth[ core ]++;
    }
    depth = irqStackDepth[ core ];

    /* Past IRQ_MAX_NESTING_DEPTH we stop recording *which* vector fired, but
       still count the nesting level so irqExit()'s matching pop, and
       irqNestingDepth()'s "are we in an interrupt at all" check, stay correct. */
    if( depth <= IRQ_MAX_NESTING_DEPTH )
    {
        irqVectorStack[ core ][ depth - 1U ] = vectorAddress;
    }
}

/**
 * @brief Records exit from the innermost active interrupt handler. See commonMacros.h.
 * @note An IRQ_EXIT() with no matching IRQ_ENTER() is a bug in the handler:
 *       a debug build stops at the assert. With asserts compiled out it's
 *       ignored rather than wrapping the depth round to 255.
 */
void irqExit( void )
{
    uint8_t const core = irqTrackerCore();

    AG_DEBUG_ASSERT( irqStackDepth[ core ] > 0U ); /* IRQ_EXIT() without a matching IRQ_ENTER() */
    if( irqStackDepth[ core ] > 0U )
    {
        irqStackDepth[ core ]--;
    }
}

/**
 * @brief Returns the current interrupt nesting depth. See commonMacros.h.
 */
uint8_t irqNestingDepth( void )
{
    IRQ_TRACKER_READ_STATE_T readState;
    uint8_t depth = 0U;

    IRQ_TRACKER_READ_BEGIN( readState );
    depth = irqStackDepth[ irqTrackerCore() ];
    IRQ_TRACKER_READ_END( readState );

    return ( depth );
}

/**
 * @brief Returns the vector address of the innermost active interrupt. See commonMacros.h.
 */
bool irqCurrentVector( uint32_t * const vectorAddress )
{
    IRQ_TRACKER_READ_STATE_T readState;
    uint8_t core = 0U;
    uint8_t depth = 0U;
    bool retValue = false;

    if( vectorAddress != NULL )
    {
        IRQ_TRACKER_READ_BEGIN( readState );
        core = irqTrackerCore();
        depth = irqStackDepth[ core ];
        if( ( depth > 0U ) && ( depth <= IRQ_MAX_NESTING_DEPTH ) )
        {
            *vectorAddress = irqVectorStack[ core ][ depth - 1U ];
            retValue = true;
        }
        IRQ_TRACKER_READ_END( readState );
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
#else
            /* Logging is compiled out: whatever was passed (NULL is fine) is never called. */
            (void)logCallback;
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
    uint8_t core = 0U;

    THIS->_driverControl._driverInfo._isInitialized = false;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
    THIS->logMessageFunction = NULL;
    droppedIsrWaiters = 0U;
#endif
    THIS->createErrorFunction = NULL;
    THIS->rePendInterruptFunction = NULL;
    THIS->yieldFunction = NULL;
    /* Only the calling thread's copy on desktop builds (the tracker is
       per thread there) -- which is the one the test is about to use. */
    for( core = 0U; core < IRQ_TRACKER_CORE_COUNT; core++ )
    {
        irqStackDepth[ core ] = 0U;
    }
}
#endif

/**
 * @brief Function to get the mutex driver information.
 */
sCommonDriverAccessorStruct_t const * getMutexDriverInfoAccessors( void )
{
    return (sCommonDriverAccessorStruct_t const *)( &THIS->_driverControl._driverAccessors );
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
    else if( inInterruptContext() == true )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        /* Can fail (EAGAIN/ENOMEM: out of resources). */
        if( pthread_mutex_init( &mutex->nativeHandle, NULL ) != 0 )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        /* Can fail (out of kernel handles, etc.). */
        mutex->nativeHandle = CreateMutex( NULL, FALSE, NULL );
        if( mutex->nativeHandle == NULL )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        /* Binary semaphore: starts available, never counts above 1. Only
           fails for a bad limit, which these constants can't be -- checked
           anyway so a failure is never mistaken for a usable mutex. */
        if( k_sem_init( &mutex->nativeHandle, 1U, 1U ) != 0 )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#endif
        /* MUTEX_BACKEND_CUSTOM: nothing native to initialize -- 'locked' below is the whole primitive. */

        if( retValue._errorCode == ERROR_NONE )
        {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
            mutex->ownerToken = 0U;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
            mutex->ownerThreadId = 0U;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
            mutex->ownerThread = NULL;
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
            mutex->ownerThread = 0U;
#endif
            mutex->locked = false;
            mutex->isrWaiterCount = 0U;
            for( i = 0U; i < MUTEX_MAX_ISR_WAITERS; i++ )
            {
                mutex->isrWaiters[i].vectorAddress = 0U;
                mutex->isrWaiters[i].valid = false;
            }
            /* Last, so the mutex only counts as usable once it really is. */
            mutex->initMarker = MUTEX_INIT_MARKER;
        }
    }

    MUTEX_LOG_FAILURE( retValue, "mutexInit" );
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
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        /* Never initialized, or already destroyed: there's no native handle
           to tear down, and closing whatever garbage is there could hit
           something else's handle. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( inInterruptContext() == true )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT, NULL );
    }
    else if( mutex->locked == true )
    {
        /* Refused even for the holder: tearing down a held mutex is undefined
           for pthread, closes a handle others are waiting on for Win32, and
           would strand any interrupts recorded as waiting (they only get
           re-pended by an unlock). Unlock first, then destroy. */
        retValue = CREATE_ERROR( ERROR_MUTEX_DESTROY_WHILE_LOCKED, NULL );
    }
    else
    {
        /* First, so nothing else treats it as usable while it's torn down. */
        mutex->initMarker = 0U;
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        /* EBUSY here means another thread locked it after the check above. */
        if( pthread_mutex_destroy( &mutex->nativeHandle ) != 0 )
        {
            mutex->initMarker = MUTEX_INIT_MARKER; /* still a working mutex */
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        if( mutex->nativeHandle != NULL )
        {
            if( CloseHandle( mutex->nativeHandle ) == FALSE )
            {
                mutex->initMarker = MUTEX_INIT_MARKER; /* handle still open */
                retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
            }
            else
            {
                mutex->nativeHandle = NULL;
            }
        }
#endif
        /* MUTEX_BACKEND_ZEPHYR (k_sem)/MUTEX_BACKEND_CUSTOM: nothing native to tear down. */

        if( retValue._errorCode == ERROR_NONE )
        {
            /* Unlocked, so the unlock that freed it already re-pended and
               emptied the waiter list; cleared again only so a destroyed
               mutex holds no stale entries. */
            mutex->isrWaiterCount = 0U;
        }
    }

    MUTEX_LOG_FAILURE( retValue, "mutexDestroy" );
    return ( retValue );
}

/**
 * @brief Attempts a single non-blocking native acquire, syncing mutex->locked on success.
 * @note Shared by mutexTryLock() and mutexTryLockFromISR() (and the custom
 *       backend's mutexLock()) so the four backend codepaths only need to be
 *       written (and kept correct) once.
 * @param mutex The mutex to try.
 * @param acquired Set true if it was taken, false otherwise.
 * @return true if the OS call worked -- whether it took the mutex or found it
 *         busy. false if it failed for any other reason (bad handle, etc.),
 *         in which case *acquired is false and the caller reports
 *         ERROR_MUTEX_NATIVE_CALL_FAILED.
 */
static bool tryAcquireNative( sMutex_t * const mutex, bool * const acquired )
{
    bool nativeCallWorked = true;

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    {
        int const result = pthread_mutex_trylock( &mutex->nativeHandle );

        *acquired = ( result == 0 );
        nativeCallWorked = ( ( result == 0 ) || ( result == EBUSY ) );
    }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    {
        DWORD const waitResult = WaitForSingleObject( mutex->nativeHandle, 0U );

        /* WAIT_ABANDONED means the previous holder's thread exited without
           unlocking. Windows still hands ownership to us in that case, so it
           counts as acquired -- treating it as a failure would leave us
           holding a mutex nobody ever releases. WAIT_TIMEOUT is just "busy";
           anything else (WAIT_FAILED) is a real failure. */
        *acquired = ( ( waitResult == WAIT_OBJECT_0 ) || ( waitResult == WAIT_ABANDONED ) );
        nativeCallWorked = ( ( *acquired == true ) || ( waitResult == WAIT_TIMEOUT ) );
    }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    {
        /* K_NO_WAIT: allowed from an interrupt, unlike any k_mutex call.
           -EBUSY is "not available right now"; -EAGAIN is accepted too in
           case a kernel version reports a zero-length wait that way. */
        int const result = k_sem_take( &mutex->nativeHandle, K_NO_WAIT );

        *acquired = ( result == 0 );
        nativeCallWorked = ( ( result == 0 ) || ( result == -EBUSY ) || ( result == -EAGAIN ) );
    }
#else /* MUTEX_BACKEND_CUSTOM */
    {
        CRITICAL_STATE_T criticalState;

#if defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
        /* Asked before the critical section, so the hook never runs with
           interrupts off. */
        uintptr_t const callerId = MUTEX_CUSTOM_CALLER_ID();
#endif

        *acquired = false;
        CRITICAL_ENTER( criticalState );
        if( mutex->locked == false )
        {
#if defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
            /* Owner in the same step as 'locked', so nobody ever sees the
               mutex locked with a stale owner. */
            mutex->ownerThread = callerId;
#endif
            mutex->locked = true;
            *acquired = true;
        }
        CRITICAL_EXIT( criticalState );
    }
#endif

    if( *acquired == true )
    {
        markAcquired( mutex );
    }

    return ( nativeCallWorked );
}

/**
 * @brief Locks a mutex, blocking the calling thread until it's available or
 *        timeoutMs elapses (0 means block indefinitely).
 */
sErrorCompact_t mutexLock( sMutex_t * const mutex, uint32_t const timeoutMs )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    bool acquired = false;
    bool nativeCallFailed = false; /* the OS wait failed for a reason other than timing out */

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( inInterruptContext() == true )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else if( isHeldByCaller( mutex ) == true )
    {
        /* Locking again would deadlock forever (pthread, Zephyr's semaphore)
           or quietly nest (Win32) -- report it instead. */
        retValue = CREATE_ERROR( ERROR_MUTEX_ALREADY_LOCKED, NULL );
    }
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        if( timeoutMs == 0U )
        {
            int const result = pthread_mutex_lock( &mutex->nativeHandle );

            /* Waiting forever can't time out: any failure is a real one. */
            acquired = ( result == 0 );
            nativeCallFailed = ( result != 0 );
        }
        else
        {
            /* Both calls take an *absolute* deadline, not a duration. */
            struct timespec deadline;
            long nanosecondsToAdd = 0L;
            int result = 0;

#if defined( MUTEX_HAVE_PTHREAD_MUTEX_CLOCKLOCK )
            /* Measure against the monotonic clock, so changing the system
               time (NTP, the user, a VM resuming) can't stretch or cut short
               the wait. CMake defines this when the C library has
               pthread_mutex_clocklock() (glibc 2.30+). */
            (void)clock_gettime( CLOCK_MONOTONIC, &deadline );
#else
            /* No pthread_mutex_clocklock() here, so pthread_mutex_timedlock()
               it is -- that only takes a wall-clock (CLOCK_REALTIME) deadline,
               so a change to the system time during the wait changes how
               long it really waits. */
            (void)clock_gettime( CLOCK_REALTIME, &deadline );
#endif
            deadline.tv_sec += (time_t)( timeoutMs / 1000U );
            nanosecondsToAdd = (long)( timeoutMs % 1000U ) * 1000000L;
            deadline.tv_nsec += nanosecondsToAdd;
            if( deadline.tv_nsec >= 1000000000L )
            {
                deadline.tv_sec += 1;
                deadline.tv_nsec -= 1000000000L;
            }

#if defined( MUTEX_HAVE_PTHREAD_MUTEX_CLOCKLOCK )
            result = pthread_mutex_clocklock( &mutex->nativeHandle, CLOCK_MONOTONIC, &deadline );
#else
            result = pthread_mutex_timedlock( &mutex->nativeHandle, &deadline );
#endif
            acquired = ( result == 0 );
            nativeCallFailed = ( ( result != 0 ) && ( result != ETIMEDOUT ) );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        {
            DWORD const waitMs = ( timeoutMs == 0U ) ? INFINITE : (DWORD)timeoutMs;
            DWORD const waitResult = WaitForSingleObject( mutex->nativeHandle, waitMs );

            /* WAIT_ABANDONED still gives us ownership -- see tryAcquireNative().
               WAIT_TIMEOUT is the only "timed out"; WAIT_FAILED is a bad handle. */
            acquired = ( ( waitResult == WAIT_OBJECT_0 ) || ( waitResult == WAIT_ABANDONED ) );
            nativeCallFailed = ( ( acquired == false ) && ( waitResult != WAIT_TIMEOUT ) );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        {
            k_timeout_t const waitFor = ( timeoutMs == 0U ) ? K_FOREVER : K_MSEC( timeoutMs );
            int const result = k_sem_take( &mutex->nativeHandle, waitFor );

            /* -EAGAIN: the wait timed out. -EBUSY: not available and no wait
               (shouldn't happen here, but it's still "busy", not a fault). */
            acquired = ( result == 0 );
            nativeCallFailed = ( ( result != 0 ) && ( result != -EAGAIN ) && ( result != -EBUSY ) );
        }
#else /* MUTEX_BACKEND_CUSTOM -- tryAcquireNative() can't fail on this backend. */
        (void)tryAcquireNative( mutex, &acquired );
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
                (void)tryAcquireNative( mutex, &acquired );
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
            (void)tryAcquireNative( mutex, &acquired );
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
        else if( nativeCallFailed == true )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
        else
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_PEND_TIMEOUT, NULL );
        }
    }

    MUTEX_LOG_FAILURE( retValue, "mutexLock" );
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
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        *acquired = false;
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        *acquired = false;
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( inInterruptContext() == true )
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
    else if( tryAcquireNative( mutex, acquired ) == false )
    {
        retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
    }

    MUTEX_LOG_FAILURE( retValue, "mutexTryLock" );
    return ( retValue );
}

/**
 * @brief Unlocks a mutex and re-pends any interrupts recorded as waiting on it.
 */
sErrorCompact_t mutexUnlock( sMutex_t * const mutex )
{
    sErrorCompact_t retValue = BLANK_ERROR_STRUCT;
    sMutexIsrWaiter_t waitersToRePend[ MUTEX_MAX_ISR_WAITERS ];
    uint8_t waitersToRePendCount = 0U;
    WAITER_LIST_STATE_T waiterListState;
    uint8_t i = 0U;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
    uint32_t droppedToReport = 0U;
    bool const fromThread = ( inInterruptContext() == false );
#endif

    if( mutex == NULL )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
#if ( MUTEX_TRACKS_OWNER == DEF_TRUE )
    else if( isHeldByCaller( mutex ) == false )
    {
        /* Not ours to release. Checked here, before touching anything,
           because the native unlock call would refuse anyway (Win32), be
           undefined behavior (pthread), or happily release someone else's
           hold (Zephyr's semaphore has no owner) -- and before this check existed
           we cleared 'locked' and re-pended the ISR waiters regardless. */
        retValue = CREATE_ERROR( ERROR_MUTEX_NOT_OWNER, NULL );
    }
#endif
    else
    {
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
        /* Clear our bookkeeping *before* releasing: the moment the native
           unlock happens another thread can grab the mutex and set these
           itself, and we must not overwrite that afterward. Clearing the
           owner is also what keeps isHeldByCaller() honest -- see there. */
        mutex->ownerToken = 0U;
        mutex->locked = false;
        if( pthread_mutex_unlock( &mutex->nativeHandle ) != 0 )
        {
            mutex->ownerToken = MUTEX_PTHREAD_CALLER_TOKEN();
            mutex->locked = true;
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
        /* Same ordering reason as the pthread branch above. */
        mutex->locked = false;
        mutex->ownerThreadId = 0U;
        if( ReleaseMutex( mutex->nativeHandle ) == FALSE )
        {
            mutex->ownerThreadId = GetCurrentThreadId();
            mutex->locked = true;
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
        /* Same ordering reason as the pthread branch above: k_sem_give() can
           switch straight to a thread waiting on this mutex, which records
           itself as the owner -- clearing ours after we resume would wipe
           that out. k_sem_give() can't fail, and is allowed from an ISR. */
        mutex->ownerThread = NULL;
        mutex->locked = false;
        k_sem_give( &mutex->nativeHandle );
#else /* MUTEX_BACKEND_CUSTOM */
        {
            CRITICAL_STATE_T criticalState;

            CRITICAL_ENTER( criticalState );
#if defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
            mutex->ownerThread = 0U; /* see isHeldByCaller() */
#endif
            mutex->locked = false;
            CRITICAL_EXIT( criticalState );
        }
#endif

        /* Only wake the waiting interrupts if the mutex was really released. */
        if( retValue._errorCode == ERROR_NONE )
        {
            /* Copy the waiters out and empty the list in one guarded step.
               The moment the mutex was released above, another thread may
               have taken it and an interrupt may have failed against *that*
               holder and recorded itself here. Reading and emptying in one
               step means such a waiter is either in our copy (re-pended now)
               or recorded after (kept for the next unlock) -- never cleared
               without being re-pended, which is what the old read-then-zero
               loop could do. */
            WAITER_LIST_LOCK( waiterListState );
            for( i = 0U; i < mutex->isrWaiterCount; i++ )
            {
                if( mutex->isrWaiters[i].valid == true )
                {
                    waitersToRePend[ waitersToRePendCount ] = mutex->isrWaiters[i];
                    waitersToRePendCount++;
                }
                mutex->isrWaiters[i].valid = false;
                mutex->isrWaiters[i].vectorAddress = 0U;
            }
            mutex->isrWaiterCount = 0U;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
            /* Only a thread can log, so only a thread collects the count. */
            if( true == fromThread )
            {
                droppedToReport = droppedIsrWaiters;
                droppedIsrWaiters = 0U;
            }
#endif
            WAITER_LIST_UNLOCK( waiterListState );

            /* Re-pend with the guard released: a re-pended interrupt may run
               straight away and call mutexTryLockFromISR(), which takes it. */
            if( THIS->rePendInterruptFunction != NULL )
            {
                for( i = 0U; i < waitersToRePendCount; i++ )
                {
                    THIS->rePendInterruptFunction( waitersToRePend[i].vectorAddress );
                }
            }
        }
    }

#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
    if( droppedToReport > 0U )
    {
        mutexLogInternal( (uint16_t)__LINE__, LOGGING_TYPE_WARNING, "mutexTryLockFromISR",
                          "interrupts found a waiter list full (MUTEX_MAX_ISR_WAITERS) and will not be re-pended; count",
                          droppedToReport );
    }
#endif
    MUTEX_LOG_FAILURE( retValue, "mutexUnlock" );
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
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else
    {
        *isLocked = mutex->locked;
    }

    MUTEX_LOG_FAILURE( retValue, "mutexIsLocked" );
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
    bool waiterListFull = false;
    bool nativeCallFailed = false;
    WAITER_LIST_STATE_T waiterListState;

    if( ( mutex == NULL ) || ( acquired == NULL ) )
    {
        retValue = CREATE_ERROR( ERROR_NULL_POINTER, NULL );
    }
    else if( THIS->_driverControl._driverInfo._isInitialized == false )
    {
        *acquired = false;
        /* initMutexDriver() hasn't run (or was undone): no error callback
           registered, nothing to re-pend interrupts with. */
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( mutex->initMarker != MUTEX_INIT_MARKER )
    {
        *acquired = false;
        retValue = CREATE_ERROR( ERROR_UNINITIALIZED, NULL );
    }
    else if( irqCurrentVector( &vectorAddress ) == false )
    {
        *acquired = false;
        retValue = CREATE_ERROR( ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT,
                                 NULL );
    }
    else
    {
        /* The try and the waiter record are one guarded step, so a thread's
           mutexUnlock() can't empty the list between "found it busy" and
           "recorded myself" (desktop), and a nested interrupt can't record
           into the same slot (real targets). */
        WAITER_LIST_LOCK( waiterListState );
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
            nativeCallFailed = ( tryAcquireNative( mutex, acquired ) == false );
        }

        /* Only a mutex that's really busy gets a waiter: after an OS failure
           nobody will ever unlock it to re-pend us. */
        if( ( *acquired == false ) && ( nativeCallFailed == false ) )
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
                    waiterListFull = true;
#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
                    droppedIsrWaiters++;
#endif
                }
            }
        }
        WAITER_LIST_UNLOCK( waiterListState );

        /* Reported outside the guard, so the error callback never runs with
           interrupts off. */
        if( nativeCallFailed == true )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_NATIVE_CALL_FAILED, NULL );
        }
        else if( waiterListFull == true )
        {
            retValue = CREATE_ERROR( ERROR_MUTEX_ISR_WAITER_LIST_FULL,
                                     NULL );
        }
    }

    MUTEX_LOG_FAILURE( retValue, "mutexTryLockFromISR" );
    return ( retValue );
}

/************************ Static Function Implementations ***************/
/**
 * @brief Records that the calling thread now holds the mutex.
 * @param mutex Pointer to the mutex that was just acquired.
 * @note isHeldByCaller() only reads the owner, never 'locked', so the
 *       order of these two writes doesn't matter for it -- see there.
 */
static void markAcquired( sMutex_t * const mutex )
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    mutex->ownerToken = MUTEX_PTHREAD_CALLER_TOKEN();
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    mutex->ownerThreadId = GetCurrentThreadId();
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    /* In an ISR, k_current_get() is the thread that was interrupted, which
       doesn't hold anything -- record "an interrupt" instead. */
    mutex->ownerThread = MUTEX_ZEPHYR_CALLER_ID();
#endif
    /* MUTEX_BACKEND_CUSTOM: the owner (if tracked at all) was already set
       together with 'locked' inside tryAcquireNative()'s critical section. */
    mutex->locked = true;
}

/**
 * @brief Reports whether the calling thread is the one holding the mutex.
 * @param mutex Pointer to the mutex to check.
 * @return true if the caller holds the mutex. Always false on
 *         MUTEX_BACKEND_CUSTOM without MUTEX_CUSTOM_CURRENT_THREAD_ID, which
 *         doesn't track an owner. On Zephyr and custom an
 *         interrupt counts as holding a mutex taken from interrupt context.
 * @note Reads only the owner field -- deliberately not 'locked'. Another
 *       thread writes both when it takes the mutex, and a CPU with weak
 *       memory ordering (ARM, Apple silicon) may show us its new 'locked'
 *       alongside an *old* owner. Reading both used to let a thread that had
 *       held the mutex earlier see "locked, owner = me" and wrongly get
 *       ERROR_MUTEX_ALREADY_LOCKED. The owner alone is safe because every
 *       holder clears it to "nobody" before releasing: a thread never reads
 *       an older value of a field than one it wrote itself, so after our own
 *       clear we can only see "nobody" or a later holder -- never our own ID
 *       again unless we really took the mutex again. (x86 doesn't reorder
 *       this way, which is why desktop tests never showed it.)
 * @note Relies on the owner field being read and written whole, which holds
 *       for an aligned pointer-sized field on every supported CPU.
 */
static bool isHeldByCaller( sMutex_t const * const mutex )
{
    bool retValue = false;

#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    retValue = ( mutex->ownerToken == MUTEX_PTHREAD_CALLER_TOKEN() );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    retValue = ( mutex->ownerThreadId == GetCurrentThreadId() );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    retValue = ( mutex->ownerThread == MUTEX_ZEPHYR_CALLER_ID() );
#elif defined( MUTEX_CUSTOM_CURRENT_THREAD_ID ) /* MUTEX_BACKEND_CUSTOM */
    retValue = ( mutex->ownerThread == MUTEX_CUSTOM_CALLER_ID() );
#else
    (void)mutex;
#endif

    return ( retValue );
}

#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
/* Set while a log call is running -- see the logging notes at the top. */
static volatile bool logCallInProgress = false;

/**
 * @brief Logs one event through the registered log callback, if it's safe to.
 * @param lineNumber Source line, for the log.
 * @param type Severity.
 * @param operation Which public function it happened in.
 * @param what What went wrong.
 * @param value Printed after the message (an error code or a count).
 */
static void mutexLogInternal( uint16_t const lineNumber,
                              eLoggingType_t const type,
                              char const * const operation,
                              char const * const what,
                              uint32_t const value )
{
    if( ( THIS->logMessageFunction != NULL ) &&
        ( false == logCallInProgress ) &&
        ( false == inInterruptContext() ) )
    {
        logCallInProgress = true;
        (void)THIS->logMessageFunction( THIS->_driverControl._driverInfo._moduleID, lineNumber, type,
                                        "%s: %s (%lu)", operation, what, (unsigned long)value );
        logCallInProgress = false;
    }
}

/**
 * @brief Logs a public function's failure, if it's one worth a developer's
 *        attention. Expected outcomes -- a lock timing out, an interrupt
 *        finding the mutex busy, a NULL argument the caller is told about --
 *        aren't logged, so polling code can't flood the log.
 * @param errorCode The function's result.
 * @param lineNumber Source line, for the log.
 * @param operation Which public function.
 */
static void mutexLogFailureInternal( uint16_t const errorCode,
                                     uint16_t const lineNumber,
                                     char const * const operation )
{
    eLoggingType_t type = LOGGING_TYPE_WARNING;
    char const * what = NULL;

    switch( errorCode )
    {
        case ERROR_MUTEX_NATIVE_CALL_FAILED:
            type = LOGGING_TYPE_ERROR;
            what = "OS mutex call failed -- bad or torn-down handle, or out of OS resources; error";
            break;
        case ERROR_MUTEX_ALREADY_LOCKED:
            what = "the caller already holds this mutex (it isn't recursive); error";
            break;
        case ERROR_MUTEX_NOT_OWNER:
            what = "unlock by a thread or interrupt that doesn't hold the mutex; error";
            break;
        case ERROR_UNINITIALIZED:
            what = "mutex used before mutexInit() or after mutexDestroy(); error";
            break;
        case ERROR_MUTEX_DESTROY_WHILE_LOCKED:
            what = "destroy refused because the mutex is still locked; error";
            break;
        default:
            /* Expected or self-explanatory: not logged. */
            break;
    }

    if( what != NULL )
    {
        mutexLogInternal( lineNumber, type, operation, what, errorCode );
    }
}
#endif /* MUTEX_LOGGING_ENABLED */

/**
 * @brief Reports whether we're running in an interrupt handler.
 * @note Normally that's what IRQ_ENTER() recorded. Zephyr also knows for
 *       itself, so ask it too: then a handler that forgot IRQ_ENTER() still
 *       can't reach a blocking k_sem_take(), which Zephyr forbids in an ISR.
 */
static bool inInterruptContext( void )
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    return ( ( irqNestingDepth() > 0U ) || ( k_is_in_isr() == true ) );
#else
    return ( irqNestingDepth() > 0U );
#endif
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
