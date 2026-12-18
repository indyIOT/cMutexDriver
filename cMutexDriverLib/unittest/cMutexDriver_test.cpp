/** ***********************************************
 * @file cMutexDriver_test.cpp
 * @brief Unit tests for cMutexDriver.c
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/

#include <gtest/gtest.h>
#include <cstddef>
#include <cstdint>
#include <cstdarg>   // va_list, va_start, va_end
#include <cstdio>    // vsnprintf
#include <cstring>   // memset
#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <set>
#include <functional>
#include <memory>
#include <string>
#include "commonMacros.h"
#include "commonTypes.h"
#include "../publicInclude/cMutexDriverPub.h"
#include "../publicInclude/cMutexDriverConfig.h"
#include "../publicInclude/cMutexDriverErrorCodes.h"

/* <windows.h> used to come in through cMutexDriverPub.h and quietly turn these
   names into Windows' own error numbers (87, 111, 5023, 1460, 1247). */
static_assert( ERROR_INVALID_PARAMETER == 0x0001, "ERROR_INVALID_PARAMETER has been redefined (windows.h?)" );
static_assert( ERROR_BUFFER_OVERFLOW == 0x0003, "ERROR_BUFFER_OVERFLOW has been redefined (windows.h?)" );
static_assert( ERROR_INVALID_STATE == 0x0006, "ERROR_INVALID_STATE has been redefined (windows.h?)" );
static_assert( ERROR_TIMEOUT == 0x0007, "ERROR_TIMEOUT has been redefined (windows.h?)" );
static_assert( ERROR_ALREADY_INITIALIZED == 0x000B, "ERROR_ALREADY_INITIALIZED has been redefined (windows.h?)" );

/* After the checks above on purpose: this private header #undefs those names
   again, which would hide a public header that had renumbered them. */
#if ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
#include "cMutexDriverWindows.h" /* CloseHandle() for the bad-handle test */
#endif

/* Private to the driver (include/cMutexDriver.h). Declared here directly rather
 * than including that header, so its THIS/CREATE_ERROR/ERROR_NONE macros don't
 * leak into the test. */
extern "C" sErrorCompact_t createMutexDriverErrorSafe( uint16_t errorCode,
                                                       uint16_t fileModuleEnum,
                                                       uint16_t lineNumber,
                                                       uint8_t const * const errorMessage,
                                                       uint8_t const * const callerModuleName );

using namespace std;

#if defined( MUTEX_CUSTOM_OWNER_TEST_PORT )
/* The custom backend's "which thread is this?" hook -- see
   customOwnerTestPort.h. Hands each thread the next number from 1 up. */
extern "C" uintptr_t mutexTestCurrentThreadId( void )
{
    static atomic<uintptr_t> nextId{ 1U };
    thread_local uintptr_t const myId = nextId++;
    return myId;
}
#endif

#if defined( IRQ_TRACKER_TEST_PORT )
/* Which core the IRQ tracker thinks it's on -- see irqTrackerTestPort.h. */
extern "C" volatile uint32_t gIrqTestCurrentCore = 0U;
#endif

namespace
{
    vector<uint32_t> gRePendCalls;

    /* Optional: runs inside every re-pend, i.e. while mutexUnlock() is still
       working through its waiters. Lets a test act at exactly that moment. */
    function<void( uint32_t )> gRePendHook;

    /* What the driver passed as the message on the most recent error. */
    bool gLastErrorHadMessage = false;
    string gLastErrorMessage;

    sErrorCompact_t fakeCreateErrorCallback( uint16_t errorCode,
                                             uint16_t fileModuleEnum,
                                             uint16_t lineNumber,
                                             bool autoStoreError,
                                             uint8_t const * const errorMessage,
                                             uint8_t const * const moduleName )
    {
        (void)autoStoreError;
        (void)moduleName;

        gLastErrorHadMessage = ( errorMessage != NULL );
        gLastErrorMessage = gLastErrorHadMessage ? reinterpret_cast<char const *>( errorMessage ) : "";

        sErrorCompact_t retValue = { 0 };
        retValue._errorCode = errorCode;
        retValue._fileModuleEnum = fileModuleEnum;
        retValue._lineNumber = lineNumber;
        return retValue;
    }

    /* Every call the driver makes to the log callback, in order. Written
       from whichever thread logs; tests only read it once those are joined. */
    struct sLogCall_t
    {
        eLoggingType_t type;
        string text;
    };
    vector<sLogCall_t> gLogCalls;
    /* Optional: runs inside the log callback, e.g. to call back into the driver. */
    function<void()> gLogHook;

    sErrorCompact_t fakeLogCallback( uint16_t moduleId,
                                     uint16_t line,
                                     eLoggingType_t type,
                                     const char *message, ... )
    {
        sErrorCompact_t retValue = { 0 };
        char buffer[256];

        va_list args;
        va_start( args, message );
        vsnprintf( buffer, sizeof( buffer ), message, args );
        va_end( args );

        (void)moduleId;
        (void)line;
        gLogCalls.push_back( { type, buffer } );
        if ( gLogHook )
        {
            gLogHook();
        }

        return retValue;
    }

    void fakeRePendInterrupt( uint32_t const vectorAddress )
    {
        gRePendCalls.push_back( vectorAddress );
        if ( gRePendHook )
        {
            gRePendHook( vectorAddress );
        }
    }

    void fakeYield( uint32_t const timeoutMs )
    {
        /* MUTEX_BACKEND_CUSTOM only. A real scheduler would block for up to
           timeoutMs (or forever if 0); this fake just sleeps for a short,
           bounded amount so a test can never actually hang here even if a
           MUTEX_BACKEND_CUSTOM test build calls it with timeoutMs == 0. */
        this_thread::sleep_for( chrono::milliseconds( ( timeoutMs == 0U || timeoutMs > 50U ) ? 5U : timeoutMs ) );
    }

    /**
     * @brief Holds a mutex on a background thread until told to release it.
     * @note Needed because native mutex primitives (Win32's CRITICAL_SECTION
     *       in particular) are recursive for the *same* thread by design --
     *       matching the driver's actual requirement ("don't care about
     *       recursive, just that a different thread or interrupt can't get
     *       in while it's held"). The only correct way to test "someone else
     *       sees this as busy" is with an actual second thread, not a second
     *       call from the same thread that already holds it.
     */
    class LockHolder
    {
    public:
        explicit LockHolder( sMutex_t * const mutex )
            : mMutex( mutex ), mHeld( false ), mRelease( false )
        {
            mThread = thread( [this]()
            {
                (void)mutexLock( mMutex, 0U );
                mHeld.store( true );
                while ( mRelease.load() == false )
                {
                    this_thread::sleep_for( chrono::milliseconds( 1 ) );
                }
                (void)mutexUnlock( mMutex );
            } );

            while ( mHeld.load() == false )
            {
                this_thread::sleep_for( chrono::milliseconds( 1 ) );
            }
        }

        ~LockHolder()
        {
            mRelease.store( true );
            if ( mThread.joinable() )
            {
                mThread.join();
            }
        }

    private:
        sMutex_t * mMutex;
        atomic<bool> mHeld;
        atomic<bool> mRelease;
        thread mThread;
    };

    /** @brief Known-stable identifiers mirrored from cMutexDriver.c (private #define/static there). */
    constexpr uint16_t kMutexDriverModuleId = 64111U;
    const char * const kMutexDriverModuleName = "cMutexDriver";

    /**
     * @brief Fixture that gives every test a freshly-uninitialized driver and
     *        a freshly-zeroed IRQ nesting stack. Relies on
     *        resetMutexDriverForTest(), a UNIT_TESTS-only hook, because both
     *        the driver's control struct and the IRQ tracker are file-scope
     *        statics with no production way to reset them.
     */
    class MutexDriverTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
#if defined( IRQ_TRACKER_TEST_PORT )
            gIrqTestCurrentCore = 0U;
#endif
            resetMutexDriverForTest();
            gRePendCalls.clear();
            gRePendHook = nullptr;
            gLogCalls.clear();
            gLogHook = nullptr;
            gLastErrorHadMessage = false;
            gLastErrorMessage.clear();
        }

        void TearDown() override
        {
            gRePendHook = nullptr;
            gLogHook = nullptr;
        }

        sErrorCompact_t initValid()
        {
            return initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                    (logCallback_t)&fakeLogCallback,
                                    &fakeRePendInterrupt,
                                    &fakeYield );
        }
    };

} // namespace

/*****************************************************************************
 * sMutex_t layout
 *
 * The same invariant is also enforced at compile time in cMutexDriverPub.h
 * itself (AG_STATIC_ASSERT right after the struct definition) -- these tests
 * exist as a visible, reportable, backend-agnostic second check on the same
 * property, per request, not because the compile-time one is insufficient.
 *
 * Forced alignment is opt-in (MUTEX_STRUCT_ALIGNMENT_BYTES, 0 = off by
 * default), so the first two only run when it's turned on. The
 * cMutexDriverCustomBackendTest build turns it on, so they always run there.
 ****************************************************************************/

#if ( MUTEX_STRUCT_ALIGNMENT_BYTES > 0 )
TEST( sMutexLayout, SizeIsAMultipleOfMutexStructAlignmentBytes )
{
    EXPECT_EQ( 0U, sizeof( sMutex_t ) % MUTEX_STRUCT_ALIGNMENT_BYTES )
        << "sizeof(sMutex_t) = " << sizeof( sMutex_t )
        << ", MUTEX_STRUCT_ALIGNMENT_BYTES = " << MUTEX_STRUCT_ALIGNMENT_BYTES;
}

TEST( sMutexLayout, AlignmentIsExactlyMutexStructAlignmentBytes )
{
    // Not just "at least" -- AG_ALIGNAS on the first member sets the
    // requirement directly, so this should never be stricter/looser than
    // configured, on any of the four backends.
    EXPECT_EQ( static_cast<size_t>( MUTEX_STRUCT_ALIGNMENT_BYTES ), alignof( sMutex_t ) );
}
#endif /* MUTEX_STRUCT_ALIGNMENT_BYTES > 0 */

#if ( ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 ) && ( MUTEX_STRUCT_ALIGNMENT_BYTES == 0 ) )
TEST( sMutexLayout, Win32SizeMatchesWhatCircularBufferHardCodes )
{
    /* cCircularBufferDriver can't include this header from its public one,
       so it hard-codes this size (CIRCULAR_BUFFER_MUTEX_SIZE_BYTES = 48 on
       64-bit Windows). Catch a change here before that build breaks. */
    EXPECT_EQ( static_cast<size_t>( 6U * sizeof( void * ) ), sizeof( sMutex_t ) );
}
#endif

TEST( sMutexLayout, IsNotPackedBelowNaturalAlignment )
{
    // A #pragma pack(1) (or similar) leaking in from somewhere would shrink
    // this below what natural alignment requires without necessarily
    // tripping the two size/alignment checks above (e.g. a byte-packed
    // struct padded back out with a trailing char array could coincidentally
    // still land on a 32-byte multiple). Check the two known-multi-byte
    // members directly sit on their own natural alignment boundary instead.
    sMutex_t mutex;

    EXPECT_EQ( 0U, reinterpret_cast<uintptr_t>( &mutex.isrWaiters[0].vectorAddress ) % alignof( uint32_t ) );
    EXPECT_EQ( 0U, reinterpret_cast<uintptr_t>( &mutex ) % alignof( sMutex_t ) );
}

/*****************************************************************************
 * initMutexDriver()
 ****************************************************************************/

TEST_F( MutexDriverTest, InitWithValidParametersSucceeds )
{
    EXPECT_EQ( ERROR_NONE, initValid()._errorCode );
}

TEST_F( MutexDriverTest, InitWithNullCreateErrorCallbackFailsWithNullPointer )
{
    sErrorCompact_t errorInfo = initMutexDriver( NULL, (logCallback_t)&fakeLogCallback, NULL, NULL );
    EXPECT_EQ( ERROR_NULL_POINTER, errorInfo._errorCode );
}

#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
TEST_F( MutexDriverTest, InitWithNullLogCallbackFailsWithNullPointer )
{
    sErrorCompact_t errorInfo = initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback, NULL, NULL, NULL );
    EXPECT_EQ( ERROR_NULL_POINTER, errorInfo._errorCode );
}
#else
TEST_F( MutexDriverTest, InitWithNullLogCallbackSucceedsWhenLoggingIsOff )
{
    EXPECT_EQ( ERROR_NONE, initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback, NULL, NULL, NULL )._errorCode );
}

TEST_F( MutexDriverTest, NothingIsLoggedWhenLoggingIsOff )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t mutex;
    memset( &mutex, 0, sizeof( mutex ) );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_TRUE( gLogCalls.empty() );
}
#endif

TEST_F( MutexDriverTest, InitWithNullRePendAndYieldStillSucceeds )
{
    // Both are optional -- e.g. a desktop build with no ISRs to re-pend and a
    // backend that never calls the yield hook.
    sErrorCompact_t errorInfo = initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                                 (logCallback_t)&fakeLogCallback, NULL, NULL );
    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
}

TEST_F( MutexDriverTest, CommonErrorCodesComeBackWithTheirProjectNumbers )
{
    /* Compared with literal numbers, not names: when <windows.h> renumbered
       the names, it renumbered them in this file too, so a by-name check
       passed while the driver returned 1247 for ERROR_ALREADY_INITIALIZED. */
    ASSERT_EQ( 0U, initValid()._errorCode );
    EXPECT_EQ( 0x000BU, initValid()._errorCode ) << "ERROR_ALREADY_INITIALIZED must be 11, not Windows' 1247";
}

TEST_F( MutexDriverTest, InitCalledTwiceReturnsAlreadyInitialized )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    EXPECT_EQ( ERROR_ALREADY_INITIALIZED, initValid()._errorCode );
}

/*****************************************************************************
 * getMutexDriverInfoAccessors()
 ****************************************************************************/

TEST_F( MutexDriverTest, AccessorsReportModuleIdAndName )
{
    sCommonDriverAccessorStruct_t const * const accessors = getMutexDriverInfoAccessors();

    ASSERT_NE( nullptr, accessors );
    EXPECT_EQ( kMutexDriverModuleId, accessors->getModuleIdFunction() );
    EXPECT_STREQ( kMutexDriverModuleName, reinterpret_cast<char const *>( accessors->getModuleNameFunction() ) );
}

TEST_F( MutexDriverTest, AccessorsIsDriverInitializedReflectsState )
{
    sCommonDriverAccessorStruct_t const * const accessors = getMutexDriverInfoAccessors();

    EXPECT_FALSE( accessors->isDriverInitializedFunction() );
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    EXPECT_TRUE( accessors->isDriverInitializedFunction() );
}

/*****************************************************************************
 * mutexInit() / mutexDestroy()
 ****************************************************************************/

TEST_F( MutexDriverTest, MutexInitWithNullReturnsNullPointer )
{
    EXPECT_EQ( ERROR_NULL_POINTER, mutexInit( NULL )._errorCode );
}

TEST_F( MutexDriverTest, MutexInitLeavesMutexUnlocked )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool isLocked = true;

    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, MutexDestroyWithNullReturnsNullPointer )
{
    EXPECT_EQ( ERROR_NULL_POINTER, mutexDestroy( NULL )._errorCode );
}

TEST_F( MutexDriverTest, ZeroFilledMutexIsRejectedAsUninitialized )
{
    /* A zeroed native handle isn't a usable mutex on Win32 or Zephyr, so
       skipping mutexInit() must be reported -- not turned into a timeout,
       or worse, a "successful" lock of nothing. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    memset( &mutex, 0, sizeof( mutex ) );

    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &mutex, 10U )._errorCode );

    bool acquired = true;
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_FALSE( acquired );

    acquired = true;
    IRQ_ENTER( 71U );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    EXPECT_FALSE( acquired );
    EXPECT_EQ( 0U, mutex.isrWaiterCount ) << "an uninitialized mutex must not record waiters";

    bool isLocked = false;
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexDestroy( &mutex )._errorCode );
}

TEST_F( MutexDriverTest, DestroyedMutexIsRejectedAsUninitialized )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );

    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_FALSE( acquired );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexDestroy( &mutex )._errorCode ) << "a second destroy must not close the handle again";
}

TEST_F( MutexDriverTest, MutexInitAfterDestroyMakesItUsableAgain )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, EveryCallRefusesWhileTheDriverIsUninitialized )
{
    /* A mutex made while the driver was up stays a valid mutex, but with
       the driver down there's no error callback or re-pend function -- so
       every call must refuse rather than carry on half-configured. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    resetMutexDriverForTest();

    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_FALSE( acquired );
    acquired = true;
    IRQ_ENTER( 151U );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    EXPECT_FALSE( acquired );
    EXPECT_EQ( 0U, mutex.isrWaiterCount );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexDestroy( &mutex )._errorCode );

    /* Back up again, the same mutex works -- nothing was torn down. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );
}

TEST_F( MutexDriverTest, DestroyWhileHeldByTheCallerIsRefusedAndLeavesItUsable )
{
    /* Even the holder has to unlock first: destroying a held mutex is
       undefined for pthread and closes a handle in use on Win32. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool isLocked = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );

    EXPECT_EQ( ERROR_MUTEX_DESTROY_WHILE_LOCKED, mutexDestroy( &mutex )._errorCode );

    /* Nothing was torn down: still locked, still ours to unlock. */
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_TRUE( isLocked );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &mutex, 10U )._errorCode ) << "the second destroy attempt should have really destroyed it";
}

TEST_F( MutexDriverTest, DestroyWhileAnotherThreadHoldsItKeepsItsWaitingInterrupts )
{
    /* A waiting interrupt is only re-pended by an unlock. Destroying the
       mutex out from under its holder used to drop that waiter for good. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );

        IRQ_ENTER( 131U );
        ASSERT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
        IRQ_EXIT();
        ASSERT_FALSE( acquired );

        EXPECT_EQ( ERROR_MUTEX_DESTROY_WHILE_LOCKED, mutexDestroy( &mutex )._errorCode );
        EXPECT_EQ( 1U, mutex.isrWaiterCount );
    } /* holder unlocks here */

    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 131U, gRePendCalls[0] );
    EXPECT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );
}

TEST_F( MutexDriverTest, DestroyFromInterruptContextIsRefused )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 141U );
    EXPECT_EQ( ERROR_MUTEX_DESTROY_FROM_INTERRUPT_CONTEXT, mutexDestroy( &mutex )._errorCode );
    IRQ_EXIT();

    /* Nothing was torn down. */
    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexDestroy( &mutex )._errorCode );
}

/*****************************************************************************
 * mutexLock() / mutexTryLock() / mutexUnlock() / mutexIsLocked() -- thread context
 ****************************************************************************/

TEST_F( MutexDriverTest, LockThenUnlockRoundTrips )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool isLocked = false;

    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 0U )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_TRUE( isLocked );

    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, LockOnBusyMutexTimesOut )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex ); // a different thread holds it for the whole test body

        auto const start = chrono::steady_clock::now();
        sErrorCompact_t errorInfo = mutexLock( &mutex, 50U ); // 50ms
        auto const elapsedMs = chrono::duration_cast<chrono::milliseconds>( chrono::steady_clock::now() - start ).count();

        EXPECT_EQ( ERROR_MUTEX_PEND_TIMEOUT, errorInfo._errorCode );
        // Loose bounds -- this is timing-sensitive by nature. Should return at
        // roughly the requested timeout, not immediately and not way past it.
        EXPECT_GE( elapsedMs, 25 );
        EXPECT_LE( elapsedMs, 500 );

        bool isLocked = false;
        ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
        EXPECT_TRUE( isLocked ) << "the *other* thread should still hold it -- our timed-out attempt must not have touched that state";
    }

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, LockWithZeroTimeoutBlocksUntilHolderReleases )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    atomic<bool> holderAcquired( false );
    thread holderThenReleaser( [&mutex, &holderAcquired]()
    {
        (void)mutexLock( &mutex, 0U );
        holderAcquired.store( true );
        this_thread::sleep_for( chrono::milliseconds( 30 ) );
        (void)mutexUnlock( &mutex );
    } );

    while ( holderAcquired.load() == false )
    {
        this_thread::sleep_for( chrono::milliseconds( 1 ) );
    }

    // The other thread holds it now. A timeoutMs of 0 must actually block
    // here (not just recurse-succeed, and not time out) until it's released
    // roughly 30ms from now -- prove that with a lower bound on elapsed time.
    auto const start = chrono::steady_clock::now();
    sErrorCompact_t errorInfo = mutexLock( &mutex, 0U );
    auto const elapsedMs = chrono::duration_cast<chrono::milliseconds>( chrono::steady_clock::now() - start ).count();

    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
    EXPECT_GE( elapsedMs, 15 ) << "returned too quickly to have actually waited for the other thread's release";

    (void)mutexUnlock( &mutex );
    holderThenReleaser.join();
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockOnFreeMutexAcquires )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;

    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_TRUE( acquired );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockOnBusyMutexDoesNotAcquire )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;

    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex ); // a *different* thread now holds it

        EXPECT_EQ( ERROR_NONE, mutexTryLock( &mutex, &acquired )._errorCode );
        EXPECT_FALSE( acquired );
    } // holder releases here

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, LockUnlockWithNullReturnsNullPointer )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    EXPECT_EQ( ERROR_NULL_POINTER, mutexLock( NULL, 0U )._errorCode );
    EXPECT_EQ( ERROR_NULL_POINTER, mutexUnlock( NULL )._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    bool acquired = false;
    EXPECT_EQ( ERROR_NULL_POINTER, mutexTryLock( NULL, &acquired )._errorCode );
    EXPECT_EQ( ERROR_NULL_POINTER, mutexTryLock( &mutex, NULL )._errorCode );
    (void)mutexDestroy( &mutex );
}

/*****************************************************************************
 * IRQ_ENTER() / IRQ_EXIT() / irqNestingDepth() / irqCurrentVector()
 *
 * These are declared in commonMacros.h but implemented in cMutexDriver.c --
 * tested here rather than in cCommonMacros since that's where they live.
 ****************************************************************************/

TEST_F( MutexDriverTest, NoInterruptMeansZeroDepthAndNoCurrentVector )
{
    uint32_t vector = 0U;

    EXPECT_EQ( 0U, irqNestingDepth() );
    EXPECT_FALSE( irqCurrentVector( &vector ) );
}

TEST_F( MutexDriverTest, SingleInterruptTracksItsVector )
{
    uint32_t vector = 0U;

    IRQ_ENTER( 7U );
    EXPECT_EQ( 1U, irqNestingDepth() );
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 7U, vector );
    IRQ_EXIT();

    EXPECT_EQ( 0U, irqNestingDepth() );
    EXPECT_FALSE( irqCurrentVector( &vector ) );
}

TEST_F( MutexDriverTest, NestedInterruptsTrackInnermostVectorLifoOrder )
{
    uint32_t vector = 0U;

    IRQ_ENTER( 1U );
    IRQ_ENTER( 2U );
    IRQ_ENTER( 3U );

    EXPECT_EQ( 3U, irqNestingDepth() );
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 3U, vector );

    IRQ_EXIT();
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 2U, vector );

    IRQ_EXIT();
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 1U, vector );

    IRQ_EXIT();
    EXPECT_EQ( 0U, irqNestingDepth() );
}

TEST_F( MutexDriverTest, NestingDepthBeyondMaxStillCountsButStopsRecordingVector )
{
    // IRQ_MAX_NESTING_DEPTH is 4 -- push one more than that and confirm the
    // depth still balances correctly on the way back out, even though the
    // 5th level never got a vector-array slot.
    uint32_t i = 0U;
    for ( i = 0U; i < ( IRQ_MAX_NESTING_DEPTH + 1U ); i++ )
    {
        IRQ_ENTER( i + 100U );
    }
    EXPECT_EQ( IRQ_MAX_NESTING_DEPTH + 1U, irqNestingDepth() );

    for ( i = 0U; i < ( IRQ_MAX_NESTING_DEPTH + 1U ); i++ )
    {
        IRQ_EXIT();
    }
    EXPECT_EQ( 0U, irqNestingDepth() );
}

#if defined( _DEBUG ) || !defined( NDEBUG )
TEST_F( MutexDriverTest, ExtraIrqExitStopsAtTheAssertInDebugBuilds )
{
    /* IRQ_EXIT() without a matching IRQ_ENTER() is a handler bug, and a
       debug build should say so loudly rather than carry on. */
    EXPECT_DEATH( IRQ_EXIT(), "assert failed: irqStackDepth" );
    EXPECT_EQ( 0U, irqNestingDepth() ) << "the dying call ran in a child process; this one is untouched";
}
#else
TEST_F( MutexDriverTest, ExtraIrqExitDoesNotUnderflow )
{
    /* With asserts compiled out, the extra exit is ignored instead of
       wrapping the depth round to 255. */
    IRQ_EXIT();
    IRQ_EXIT();
    EXPECT_EQ( 0U, irqNestingDepth() );
}
#endif

/*****************************************************************************
 * mutexLock() / mutexTryLock() forbidden from interrupt context
 ****************************************************************************/

#if ( IRQ_TRACKER_PER_THREAD == DEF_TRUE )
TEST_F( MutexDriverTest, SimulatedInterruptOnOneThreadIsInvisibleToOtherThreads )
{
    /* Desktop builds simulate interrupts on ordinary threads. Before the
       tracker was per thread, one thread inside IRQ_ENTER() made every
       thread look like it was in an interrupt -- so an unrelated thread's
       mutexLock() was refused. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 101U );
    ASSERT_EQ( 1U, irqNestingDepth() );

    uint8_t otherThreadDepth = 99U;
    bool otherThreadHasVector = true;
    uint16_t otherThreadLockResult = 0xFFFFU;
    thread other( [&]()
    {
        uint32_t vector = 0U;

        otherThreadDepth = irqNestingDepth();
        otherThreadHasVector = irqCurrentVector( &vector );
        otherThreadLockResult = mutexLock( &mutex, 10U )._errorCode;
        if ( otherThreadLockResult == ERROR_NONE )
        {
            (void)mutexUnlock( &mutex );
        }
    } );
    other.join();

    EXPECT_EQ( 1U, irqNestingDepth() ) << "this thread is still in its interrupt";
    IRQ_EXIT();

    EXPECT_EQ( 0U, otherThreadDepth );
    EXPECT_FALSE( otherThreadHasVector );
    EXPECT_EQ( ERROR_NONE, otherThreadLockResult ) << "a thread not in an interrupt must be allowed to lock";

    (void)mutexDestroy( &mutex );
}
#endif /* IRQ_TRACKER_PER_THREAD */

#if defined( IRQ_TRACKER_TEST_PORT )
TEST_F( MutexDriverTest, EachCoreHasItsOwnInterruptStack )
{
    /* Two-core build: an interrupt on core 1 must not put core 0 in
       interrupt context, and each core's vectors stay in its own row. */
    uint32_t vector = 0U;

    gIrqTestCurrentCore = 1U;
    IRQ_ENTER( 111U );
    IRQ_ENTER( 112U );

    gIrqTestCurrentCore = 0U;
    EXPECT_EQ( 0U, irqNestingDepth() ) << "core 1's interrupts leaked into core 0";
    EXPECT_FALSE( irqCurrentVector( &vector ) );
    IRQ_ENTER( 101U );
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 101U, vector );

    gIrqTestCurrentCore = 1U;
    EXPECT_EQ( 2U, irqNestingDepth() );
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 112U, vector ) << "core 0's interrupt overwrote core 1's slot";
    IRQ_EXIT();
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 111U, vector );
    IRQ_EXIT();
    EXPECT_EQ( 0U, irqNestingDepth() );

    gIrqTestCurrentCore = 0U;
    EXPECT_EQ( 1U, irqNestingDepth() ) << "core 1's exits must not unwind core 0";
    IRQ_EXIT();
    EXPECT_EQ( 0U, irqNestingDepth() );
}

TEST_F( MutexDriverTest, OutOfRangeCoreIndexStaysInsideTheTracker )
{
    /* A wrong IRQ_TRACKER_CURRENT_CORE() must not write past the array --
       it's treated as core 0. */
    uint32_t vector = 0U;

    gIrqTestCurrentCore = 7U;
    IRQ_ENTER( 121U );

    gIrqTestCurrentCore = 0U;
    EXPECT_EQ( 1U, irqNestingDepth() );
    ASSERT_TRUE( irqCurrentVector( &vector ) );
    EXPECT_EQ( 121U, vector );
    IRQ_EXIT();
}
#endif /* IRQ_TRACKER_TEST_PORT */

TEST_F( MutexDriverTest, LockFromInterruptContextIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = mutexLock( &mutex, 0U );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT, errorInfo._errorCode );

    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked ) << "rejected lock attempt must not have actually locked anything";

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, MutexIfIrqTryFromThreadBlocksViaMutexLock )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    bool isLocked = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, MUTEX_IF_IRQ_TRY( &mutex, 0U, &acquired )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_TRUE( isLocked );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

#if ( MUTEX_ALLOW_TRY_LOCK_FROM_ISR != DEF_TRUE )
/* Default build: mutexTryLock() is thread-only. */

TEST_F( MutexDriverTest, TryLockFromInterruptContextIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = mutexTryLock( &mutex, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT, errorInfo._errorCode );
    EXPECT_FALSE( acquired ) << "a rejected attempt must report not acquired";

    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, MutexIfIrqTryFromInterruptIsRejectedWhenNotAllowed )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = MUTEX_IF_IRQ_TRY( &mutex, 0U, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT, errorInfo._errorCode );
    EXPECT_FALSE( acquired );

    (void)mutexDestroy( &mutex );
}

#else /* MUTEX_ALLOW_TRY_LOCK_FROM_ISR == DEF_TRUE */
/* mutexTryLock() from an ISR behaves exactly like mutexTryLockFromISR(). */

TEST_F( MutexDriverTest, TryLockFromInterruptOnFreeMutexAcquiresWhenAllowed )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = mutexTryLock( &mutex, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
    EXPECT_TRUE( acquired );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockFromInterruptOnBusyMutexRecordsWaiterWhenAllowed )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );

        IRQ_ENTER( 77U );
        sErrorCompact_t errorInfo = mutexTryLock( &mutex, &acquired );
        IRQ_EXIT();

        EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
        EXPECT_FALSE( acquired );
        EXPECT_TRUE( gRePendCalls.empty() );
    } // holder unlocks here -> must re-pend vector 77

    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 77U, gRePendCalls[0] );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, MutexIfIrqTryFromInterruptAcquiresWhenAllowed )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = MUTEX_IF_IRQ_TRY( &mutex, 0U, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
    EXPECT_TRUE( acquired );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

#endif /* MUTEX_ALLOW_TRY_LOCK_FROM_ISR */

/*****************************************************************************
 * mutexTryLockFromISR() / re-pend on mutexUnlock()
 ****************************************************************************/

TEST_F( MutexDriverTest, TryLockFromISRWithoutIrqEnterIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    sErrorCompact_t errorInfo = mutexTryLockFromISR( &mutex, &acquired );

    EXPECT_EQ( ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT, errorInfo._errorCode );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockFromISROnFreeMutexAcquires )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 9U );
    sErrorCompact_t errorInfo = mutexTryLockFromISR( &mutex, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
    EXPECT_TRUE( acquired );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, BusyMutexRecordsIsrWaiterAndUnlockRePends )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex ); // a different thread holds it

        IRQ_ENTER( 42U );
        sErrorCompact_t errorInfo = mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();

        EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
        EXPECT_FALSE( acquired );
        EXPECT_TRUE( gRePendCalls.empty() ) << "must not re-pend until the mutex actually frees up";
    } // holder's destructor unlocks here -> should trigger the re-pend, synchronously, before join() returns

    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 42U, gRePendCalls[0] );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, RepeatedTryFromSameIsrDoesNotDuplicateWaiter )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );

        // Same ISR (same vector) tries and fails twice before the mutex frees up.
        IRQ_ENTER( 11U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
    }

    EXPECT_EQ( 1U, gRePendCalls.size() ) << "the same waiting vector should only be re-pent once";

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, WaiterListFullReturnsError )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    sErrorCompact_t lastErrorInfo = { 0 };
    {
        LockHolder holder( &mutex );

        // Fill every waiter slot with a distinct vector, then try one more.
        uint32_t vectorAddress = 0U;
        for ( vectorAddress = 0U; vectorAddress < MUTEX_MAX_ISR_WAITERS; vectorAddress++ )
        {
            IRQ_ENTER( vectorAddress );
            EXPECT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
            IRQ_EXIT();
        }

        IRQ_ENTER( MUTEX_MAX_ISR_WAITERS ); // one more, distinct vector -- list is already full
        lastErrorInfo = mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
    }

    EXPECT_EQ( ERROR_MUTEX_ISR_WAITER_LIST_FULL, lastErrorInfo._errorCode );
    EXPECT_EQ( MUTEX_MAX_ISR_WAITERS, gRePendCalls.size() );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, UnlockIsAllowedFromInterruptContext )
{
    // An ISR that successfully acquired via mutexTryLockFromISR() must be
    // able to release again before returning -- unlock has no interrupt-context
    // restriction, unlike lock/tryLock.
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 3U );
    ASSERT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    ASSERT_TRUE( acquired );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    IRQ_EXIT();

    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}

/*****************************************************************************
 * Error messages
 *
 * createMutexDriverErrorSafe() looks messages up by position in a table, so
 * a missing or out-of-order entry silently gives codes the wrong message.
 ****************************************************************************/

TEST_F( MutexDriverTest, EveryMutexErrorCodeGetsItsOwnMessage )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    set<string> seenMessages;
    uint16_t errorCode = 0U;
    for ( errorCode = END_OF_COMMON_ERRORS; errorCode <= LAST_MUTEX_DRIVER_ERROR_CODE; errorCode++ )
    {
        (void)createMutexDriverErrorSafe( errorCode, kMutexDriverModuleId, 0U, NULL, NULL );

        ASSERT_TRUE( gLastErrorHadMessage ) << "error code " << errorCode << " got no message";
        EXPECT_NE( "INVALID MUTEX ERROR.", gLastErrorMessage ) << "error code " << errorCode << " fell through to the catch-all";
        EXPECT_TRUE( seenMessages.insert( gLastErrorMessage ).second )
            << "error code " << errorCode << " reuses another code's message: " << gLastErrorMessage;
    }
}

TEST_F( MutexDriverTest, ErrorMessagesMatchTheirCodes )
{
    /* Spot-check the codes the old table got wrong. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    (void)createMutexDriverErrorSafe( ERROR_MUTEX_NOT_IN_INTERRUPT_CONTEXT, kMutexDriverModuleId, 0U, NULL, NULL );
    EXPECT_NE( string::npos, gLastErrorMessage.find( "outside of an interrupt" ) ) << gLastErrorMessage;

    (void)createMutexDriverErrorSafe( ERROR_MUTEX_ISR_WAITER_LIST_FULL, kMutexDriverModuleId, 0U, NULL, NULL );
    EXPECT_NE( string::npos, gLastErrorMessage.find( "MUTEX_MAX_ISR_WAITERS" ) ) << gLastErrorMessage;

    (void)createMutexDriverErrorSafe( ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT, kMutexDriverModuleId, 0U, NULL, NULL );
    EXPECT_NE( string::npos, gLastErrorMessage.find( "initialized from interrupt" ) ) << gLastErrorMessage;
}

TEST_F( MutexDriverTest, OutOfRangeErrorCodeGetsCatchAllMessage )
{
    /* Used to read one element past the end of the table. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    (void)createMutexDriverErrorSafe( LAST_MUTEX_DRIVER_ERROR_CODE + 1U, kMutexDriverModuleId, 0U, NULL, NULL );
    ASSERT_TRUE( gLastErrorHadMessage );
    EXPECT_EQ( "INVALID MUTEX ERROR.", gLastErrorMessage );
}

TEST_F( MutexDriverTest, CommonErrorCodeGetsNoMutexMessage )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    (void)createMutexDriverErrorSafe( ERROR_NULL_POINTER, kMutexDriverModuleId, 0U, NULL, NULL );
    EXPECT_FALSE( gLastErrorHadMessage ) << "got: " << gLastErrorMessage;
}

TEST_F( MutexDriverTest, CallerSuppliedMessageIsPassedThrough )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    (void)createMutexDriverErrorSafe( ERROR_MUTEX_PEND_TIMEOUT, kMutexDriverModuleId, 0U,
                                      reinterpret_cast<uint8_t const *>( "custom text" ), NULL );
    EXPECT_EQ( "custom text", gLastErrorMessage );
}

/*****************************************************************************
 * mutexInit() -- remaining error paths
 ****************************************************************************/

TEST_F( MutexDriverTest, MutexInitBeforeDriverInitReturnsUninitialized )
{
    sMutex_t mutex;
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexInit( &mutex )._errorCode );
}

TEST_F( MutexDriverTest, MutexInitFromInterruptContextIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    IRQ_ENTER( 4U );
    sErrorCompact_t errorInfo = mutexInit( &mutex );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_MUTEX_INIT_FROM_INTERRUPT_CONTEXT, errorInfo._errorCode );
}

/*****************************************************************************
 * NULL arguments not covered above
 ****************************************************************************/

TEST_F( MutexDriverTest, IsLockedWithNullArgumentsReturnsNullPointer )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool isLocked = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NULL_POINTER, mutexIsLocked( NULL, &isLocked )._errorCode );
    EXPECT_EQ( ERROR_NULL_POINTER, mutexIsLocked( &mutex, NULL )._errorCode );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockFromISRWithNullArgumentsReturnsNullPointer )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 6U );
    EXPECT_EQ( ERROR_NULL_POINTER, mutexTryLockFromISR( NULL, &acquired )._errorCode );
    EXPECT_EQ( ERROR_NULL_POINTER, mutexTryLockFromISR( &mutex, NULL )._errorCode );
    IRQ_EXIT();

    (void)mutexDestroy( &mutex );
}

/*****************************************************************************
 * Lock with a timeout on a free mutex
 ****************************************************************************/

TEST_F( MutexDriverTest, LockWithTimeoutOnFreeMutexSucceedsImmediately )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    auto const start = chrono::steady_clock::now();
    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 1000U )._errorCode );
    auto const elapsedMs = chrono::duration_cast<chrono::milliseconds>( chrono::steady_clock::now() - start ).count();
    EXPECT_LT( elapsedMs, 100 ) << "a free mutex should not wait anywhere near the timeout";

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

/*****************************************************************************
 * ISR waiter list on unlock
 ****************************************************************************/

TEST_F( MutexDriverTest, DistinctIsrWaitersAreAllRePendedInOrder )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );

        IRQ_ENTER( 21U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
        IRQ_ENTER( 22U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
        IRQ_ENTER( 23U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
    }

    vector<uint32_t> const expected = { 21U, 22U, 23U };
    EXPECT_EQ( expected, gRePendCalls );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, SecondUnlockDoesNotRePendTheSameWaitersAgain )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );
        IRQ_ENTER( 31U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();
    }
    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 0U, mutex.isrWaiterCount );

    /* Another full lock/unlock cycle with nobody waiting. */
    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 0U )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( 1U, gRePendCalls.size() ) << "the waiter list should have been emptied by the first unlock";

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, UnlockWithNoRePendFunctionStillClearsWaiters )
{
    /* rePendInterruptFunction is optional -- unlock must not call through a
       NULL pointer, and must still empty the list. */
    ASSERT_EQ( ERROR_NONE, initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                            (logCallback_t)&fakeLogCallback, NULL, &fakeYield )._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );
        IRQ_ENTER( 41U );
        EXPECT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
        IRQ_EXIT();
        EXPECT_EQ( 1U, mutex.isrWaiterCount );
    }

    EXPECT_EQ( 0U, mutex.isrWaiterCount );
    EXPECT_TRUE( gRePendCalls.empty() );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, WaiterRecordedWhileUnlockIsRePendingIsNotLost )
{
    /* mutexUnlock() used to re-pend the waiters it saw and only then zero the
       count. If, in between, another thread took the mutex and an interrupt
       failed against that new holder and recorded itself, the zero wiped the
       new waiter out and it was never re-pended. The re-pend callback runs
       inside exactly that window, so use it to make the race happen every
       time. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    unique_ptr<LockHolder> firstHolder( new LockHolder( &mutex ) );
    unique_ptr<LockHolder> secondHolder;

    IRQ_ENTER( 51U );
    EXPECT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    ASSERT_FALSE( acquired );
    ASSERT_EQ( 1U, mutex.isrWaiterCount );

    gRePendHook = [&]( uint32_t const vectorAddress )
    {
        if ( vectorAddress == 51U )
        {
            /* The first holder has released the mutex and is re-pending.
               Another thread takes it, then an interrupt finds it busy. */
            bool isrAcquired = true;

            secondHolder.reset( new LockHolder( &mutex ) );
            IRQ_ENTER( 52U );
            EXPECT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &isrAcquired )._errorCode );
            IRQ_EXIT();
            EXPECT_FALSE( isrAcquired );
        }
    };

    firstHolder.reset(); /* unlock -> re-pends 51 -> hook runs */

    ASSERT_EQ( 1U, mutex.isrWaiterCount ) << "the interrupt that recorded itself during the re-pend was wiped from the list";
    EXPECT_EQ( 52U, mutex.isrWaiters[0].vectorAddress );
    EXPECT_TRUE( mutex.isrWaiters[0].valid );

    secondHolder.reset(); /* its unlock must re-pend 52 */

    vector<uint32_t> const expected = { 51U, 52U };
    EXPECT_EQ( expected, gRePendCalls );
    EXPECT_EQ( 0U, mutex.isrWaiterCount );

    (void)mutexDestroy( &mutex );
}

#if ( ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 ) || ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD ) || ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR ) || \
      ( ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID ) ) )
/*****************************************************************************
 * Ownership -- backends that know which thread holds the mutex
 ****************************************************************************/

#if ( MUTEX_LOGGING_ENABLED == DEF_TRUE )
/*****************************************************************************
 * Debug logging: failures worth a developer's attention are logged; expected
 * outcomes aren't; never from an interrupt, never recursively.
 ****************************************************************************/
TEST_F( MutexDriverTest, FailuresWorthKnowingAboutAreLogged )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t mutex;
    sMutex_t never;
    memset( &never, 0, sizeof( never ) );
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &never, 10U )._errorCode );
    ASSERT_EQ( 1U, gLogCalls.size() );
    EXPECT_EQ( LOGGING_TYPE_WARNING, gLogCalls[0].type );
    EXPECT_NE( string::npos, gLogCalls[0].text.find( "mutexLock" ) ) << gLogCalls[0].text;
    EXPECT_NE( string::npos, gLogCalls[0].text.find( "mutexInit" ) ) << gLogCalls[0].text;

    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_MUTEX_DESTROY_WHILE_LOCKED, mutexDestroy( &mutex )._errorCode );
    EXPECT_EQ( 2U, gLogCalls.size() );
    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    EXPECT_EQ( 2U, gLogCalls.size() ) << "success logs nothing";

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, ExpectedOutcomesAreNotLogged )
{
    /* A timeout is a normal answer for code that polls; logging it would
       flood the log. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    {
        LockHolder holder( &mutex );
        EXPECT_EQ( ERROR_MUTEX_PEND_TIMEOUT, mutexLock( &mutex, 10U )._errorCode );
    }
    EXPECT_TRUE( gLogCalls.empty() );
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, DroppedIsrWaitersAreLoggedByTheNextUnlockFromAThread )
{
    /* An interrupt can't log, so when one finds the waiter list full it is
       counted, and the next unlock from a thread reports it. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    {
        LockHolder holder( &mutex );
        for ( uint32_t vector = 1U; vector <= ( MUTEX_MAX_ISR_WAITERS + 1U ); vector++ )
        {
            IRQ_ENTER( 300U + vector );
            (void)mutexTryLockFromISR( &mutex, &acquired );
            IRQ_EXIT();
        }
        EXPECT_TRUE( gLogCalls.empty() ) << "nothing may be logged from the interrupt itself";
    } /* the holder thread unlocks here */

    ASSERT_EQ( 1U, gLogCalls.size() );
    EXPECT_NE( string::npos, gLogCalls[0].text.find( "waiter list full" ) ) << gLogCalls[0].text;
    EXPECT_NE( string::npos, gLogCalls[0].text.find( "(1)" ) ) << gLogCalls[0].text;
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, NothingIsLoggedFromAnInterrupt )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t never;
    memset( &never, 0, sizeof( never ) );
    IRQ_ENTER( 311U );
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexUnlock( &never )._errorCode );
    IRQ_EXIT();
    EXPECT_TRUE( gLogCalls.empty() );
}

TEST_F( MutexDriverTest, LogCallbackThatFailsAgainDoesNotLoopForever )
{
    /* A log callback that itself hits a logged failure (here: using a mutex
       that was never initialized) must not log again from inside the log. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );
    sMutex_t never;
    memset( &never, 0, sizeof( never ) );
    gLogHook = [&never]()
    {
        (void)mutexLock( &never, 10U );
    };
    EXPECT_EQ( ERROR_UNINITIALIZED, mutexLock( &never, 10U )._errorCode );
    EXPECT_EQ( 1U, gLogCalls.size() );
    gLogHook = nullptr;
}
#endif /* MUTEX_LOGGING_ENABLED */

/* True if the mutex's owner field reads "nobody holds it". */
static bool ownerFieldSaysNobody( sMutex_t const & mutex )
{
#if ( MUTEX_BACKEND == MUTEX_BACKEND_PTHREAD )
    return ( mutex.ownerToken == 0U );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
    return ( mutex.ownerThreadId == 0U );
#elif ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR )
    return ( mutex.ownerThread == NULL );
#else /* MUTEX_BACKEND_CUSTOM with MUTEX_CUSTOM_CURRENT_THREAD_ID */
    return ( mutex.ownerThread == 0U );
#endif
}

TEST_F( MutexDriverTest, UnlockClearsTheOwnerSoAnEarlierHolderIsNeverMistakenForTheCurrentOne )
{
    /* "Do I hold this?" reads only the owner field, which is only safe on
       weakly ordered CPUs (ARM) if every unlock clears it -- otherwise a
       thread that held the mutex earlier can read its own stale ID next to
       another thread's new lock and be told ERROR_MUTEX_ALREADY_LOCKED.
       x86 never reorders like that, so check the property directly. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    EXPECT_TRUE( ownerFieldSaysNobody( mutex ) ) << "after mutexInit()";

    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_FALSE( ownerFieldSaysNobody( mutex ) ) << "while held";
    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    EXPECT_TRUE( ownerFieldSaysNobody( mutex ) ) << "after a thread's unlock";

    IRQ_ENTER( 161U );
    ASSERT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    ASSERT_TRUE( acquired );
    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    IRQ_EXIT();
    EXPECT_TRUE( ownerFieldSaysNobody( mutex ) ) << "after an interrupt's unlock";

    /* The symptom itself: this thread held it before; now another does.
       This thread must be told "busy", never "you already hold it". */
    {
        LockHolder holder( &mutex );
        EXPECT_EQ( ERROR_MUTEX_PEND_TIMEOUT, mutexLock( &mutex, 10U )._errorCode );
    }

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, LockTwiceFromSameThreadReturnsAlreadyLocked )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 0U )._errorCode );
    EXPECT_EQ( ERROR_MUTEX_ALREADY_LOCKED, mutexLock( &mutex, 0U )._errorCode );

    /* One unlock must fully release it: before the fix, Win32 nested the
       second lock, so after one unlock 'locked' read false while the mutex
       was in fact still held and no other thread could get it. */
    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );

    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    bool otherThreadAcquired = false;
    thread other( [&mutex, &otherThreadAcquired]()
    {
        (void)mutexTryLock( &mutex, &otherThreadAcquired );
        if ( otherThreadAcquired == true )
        {
            (void)mutexUnlock( &mutex );
        }
    } );
    other.join();
    EXPECT_TRUE( otherThreadAcquired ) << "another thread should be able to take the mutex after one unlock";

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, TryLockTwiceFromSameThreadReturnsAlreadyLocked )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    ASSERT_EQ( ERROR_NONE, mutexTryLock( &mutex, &acquired )._errorCode );
    ASSERT_TRUE( acquired );

    acquired = true;
    EXPECT_EQ( ERROR_MUTEX_ALREADY_LOCKED, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_FALSE( acquired );

    (void)mutexUnlock( &mutex );
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, UnlockFromNonOwnerThreadIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex ); /* a different thread holds it */

        IRQ_ENTER( 51U );
        (void)mutexTryLockFromISR( &mutex, &acquired );
        IRQ_EXIT();

        EXPECT_EQ( ERROR_MUTEX_NOT_OWNER, mutexUnlock( &mutex )._errorCode );

        bool isLocked = false;
        ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
        EXPECT_TRUE( isLocked ) << "a rejected unlock must leave the holder's lock alone";
        EXPECT_TRUE( gRePendCalls.empty() ) << "a rejected unlock must not wake the waiting interrupts";
    } /* the real holder releases here */

    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 51U, gRePendCalls[0] );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, UnlockOfUnlockedMutexReturnsNotOwner )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_MUTEX_NOT_OWNER, mutexUnlock( &mutex )._errorCode );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, IsrOnTopOfHoldingThreadSeesMutexAsBusy )
{
    /* Desktop builds run "interrupts" on whatever thread calls IRQ_ENTER().
       If that thread holds the mutex, the ISR must see it as busy and wait
       its turn -- not nest into it. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexLock( &mutex, 0U )._errorCode );

    IRQ_ENTER( 61U );
    EXPECT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    EXPECT_FALSE( acquired );

    ASSERT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    ASSERT_EQ( 1U, gRePendCalls.size() );
    EXPECT_EQ( 61U, gRePendCalls[0] );

    (void)mutexDestroy( &mutex );
}
#endif /* backends that track the owner */

#if ( MUTEX_BACKEND == MUTEX_BACKEND_ZEPHYR ) || \
    ( ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM ) && defined( MUTEX_CUSTOM_CURRENT_THREAD_ID ) )
TEST_F( MutexDriverTest, MutexTakenByAnIsrIsReleasedOnlyByAnIsr )
{
    /* On Zephyr, and the custom backend with owner tracking, a mutex taken
       in an interrupt is owned by "an interrupt", not by whichever thread
       happened to be interrupted -- so that thread can't release it out from
       under the handler. (pthread/Win32 track the OS thread, and desktop
       builds run simulated interrupts on the calling thread, so there the
       "interrupt" and the thread are the same owner.) */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    bool isLocked = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 81U );
    ASSERT_EQ( ERROR_NONE, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    ASSERT_TRUE( acquired );

    EXPECT_EQ( ERROR_MUTEX_NOT_OWNER, mutexUnlock( &mutex )._errorCode );
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_TRUE( isLocked );

    IRQ_ENTER( 81U );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );
    IRQ_EXIT();
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}
#endif /* MUTEX_BACKEND_ZEPHYR || owner-tracking MUTEX_BACKEND_CUSTOM */

#if ( MUTEX_BACKEND == MUTEX_BACKEND_WIN32 )
TEST_F( MutexDriverTest, AbandonedMutexIsAcquiredByNextLocker )
{
    /* If the holder's thread exits without unlocking, Windows hands the mutex
       to the next waiter with WAIT_ABANDONED. That waiter owns it -- the
       driver used to report ERROR_TIMEOUT and leave it held forever. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    thread quitter( [&mutex]()
    {
        (void)mutexLock( &mutex, 0U ); /* ...and exit without unlocking */
    } );
    quitter.join();

    EXPECT_EQ( ERROR_NONE, mutexLock( &mutex, 100U )._errorCode );
    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );

    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, BadNativeHandleIsReportedAsOsFailureNotTimeout )
{
    /* A broken handle used to come back as ERROR_TIMEOUT, so a torn-down or
       corrupted mutex looked like ordinary contention. Break it behind the
       driver's back and check every way in says what really happened. */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = true;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    /* NULL rather than a closed handle: a closed handle's value can be
       reused by another object in the process before the test ends. */
    (void)CloseHandle( mutex.nativeHandle );
    mutex.nativeHandle = NULL;

    EXPECT_EQ( ERROR_MUTEX_NATIVE_CALL_FAILED, mutexLock( &mutex, 10U )._errorCode );
    EXPECT_EQ( ERROR_MUTEX_NATIVE_CALL_FAILED, mutexLock( &mutex, 0U )._errorCode ) << "wait-forever must not hang on a bad handle";

    EXPECT_EQ( ERROR_MUTEX_NATIVE_CALL_FAILED, mutexTryLock( &mutex, &acquired )._errorCode );
    EXPECT_FALSE( acquired );

    acquired = true;
    IRQ_ENTER( 91U );
    EXPECT_EQ( ERROR_MUTEX_NATIVE_CALL_FAILED, mutexTryLockFromISR( &mutex, &acquired )._errorCode );
    IRQ_EXIT();
    EXPECT_FALSE( acquired );
    EXPECT_EQ( 0U, mutex.isrWaiterCount ) << "nobody will ever unlock a broken mutex to re-pend this interrupt";

    (void)mutexDestroy( &mutex ); /* skips CloseHandle for the NULL handle */
}
#endif /* MUTEX_BACKEND_WIN32 */

#if ( MUTEX_BACKEND == MUTEX_BACKEND_CUSTOM )
/*****************************************************************************
 * MUTEX_BACKEND_CUSTOM only -- built as cMutexDriverCustomBackendTest
 ****************************************************************************/

TEST_F( MutexDriverTest, CustomLockWithZeroTimeoutAndNoYieldWaitsForRelease )
{
    /* timeoutMs == 0 means "forever". With no yield function registered,
       this used to give up and return ERROR_TIMEOUT immediately. */
    ASSERT_EQ( ERROR_NONE, initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                            (logCallback_t)&fakeLogCallback, &fakeRePendInterrupt, NULL )._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    atomic<bool> holderAcquired( false );
    thread holderThenReleaser( [&mutex, &holderAcquired]()
    {
        (void)mutexLock( &mutex, 0U );
        holderAcquired.store( true );
        this_thread::sleep_for( chrono::milliseconds( 30 ) );
        (void)mutexUnlock( &mutex );
    } );

    while ( holderAcquired.load() == false )
    {
        this_thread::sleep_for( chrono::milliseconds( 1 ) );
    }

    auto const start = chrono::steady_clock::now();
    sErrorCompact_t errorInfo = mutexLock( &mutex, 0U );
    auto const elapsedMs = chrono::duration_cast<chrono::milliseconds>( chrono::steady_clock::now() - start ).count();

    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
    EXPECT_GE( elapsedMs, 15 ) << "returned too quickly to have actually waited for the other thread's release";

    (void)mutexUnlock( &mutex );
    holderThenReleaser.join();
    (void)mutexDestroy( &mutex );
}

TEST_F( MutexDriverTest, CustomLockWithTimeoutAndNoYieldFailsRightAway )
{
    /* With a timeout but no way to wait (no yield function, no clock),
       the documented behavior is a single check and then ERROR_MUTEX_PEND_TIMEOUT. */
    ASSERT_EQ( ERROR_NONE, initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                            (logCallback_t)&fakeLogCallback, &fakeRePendInterrupt, NULL )._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    {
        LockHolder holder( &mutex );
        EXPECT_EQ( ERROR_MUTEX_PEND_TIMEOUT, mutexLock( &mutex, 50U )._errorCode );
    }

    (void)mutexDestroy( &mutex );
}

#if !defined( MUTEX_CUSTOM_CURRENT_THREAD_ID )
TEST_F( MutexDriverTest, CustomUnlockOfUnlockedMutexIsHarmless )
{
    /* No owner tracking without the scheduler hook, so there's nothing to
       reject. (With it, the ownership tests above expect ERROR_MUTEX_NOT_OWNER.) */
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    EXPECT_EQ( ERROR_NONE, mutexUnlock( &mutex )._errorCode );

    bool isLocked = true;
    ASSERT_EQ( ERROR_NONE, mutexIsLocked( &mutex, &isLocked )._errorCode );
    EXPECT_FALSE( isLocked );

    (void)mutexDestroy( &mutex );
}
#endif /* !MUTEX_CUSTOM_CURRENT_THREAD_ID */
#endif /* MUTEX_BACKEND_CUSTOM */
