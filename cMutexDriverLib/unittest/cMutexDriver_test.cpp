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
#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include "commonMacros.h"
#include "commonTypes.h"
#include "../publicInclude/cMutexDriverPub.h"
#include "../publicInclude/cMutexDriverConfig.h"
#include "../publicInclude/cMutexDriverErrorCodes.h"

using namespace std;

namespace
{
    vector<uint32_t> gRePendCalls;

    sErrorCompact_t fakeCreateErrorCallback( uint16_t errorCode,
                                             uint16_t fileModuleEnum,
                                             uint16_t lineNumber,
                                             bool autoStoreError,
                                             uint8_t const * const errorMessage,
                                             uint8_t const * const moduleName )
    {
        (void)autoStoreError;
        (void)errorMessage;
        (void)moduleName;

        sErrorCompact_t retValue = { 0 };
        retValue._errorCode = errorCode;
        retValue._fileModuleEnum = fileModuleEnum;
        retValue._lineNumber = lineNumber;
        return retValue;
    }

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

        cout << "[Module " << moduleId << ", Line " << line
             << ", Type " << type << "] " << buffer << endl;

        return retValue;
    }

    void fakeRePendInterrupt( uint32_t const vectorAddress )
    {
        gRePendCalls.push_back( vectorAddress );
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
            resetMutexDriverForTest();
            gRePendCalls.clear();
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
 ****************************************************************************/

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

TEST_F( MutexDriverTest, InitWithNullLogCallbackFailsWithNullPointer )
{
    sErrorCompact_t errorInfo = initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback, NULL, NULL, NULL );
    EXPECT_EQ( ERROR_NULL_POINTER, errorInfo._errorCode );
}

TEST_F( MutexDriverTest, InitWithNullRePendAndYieldStillSucceeds )
{
    // Both are optional -- e.g. a desktop build with no ISRs to re-pend and a
    // backend that never calls the yield hook.
    sErrorCompact_t errorInfo = initMutexDriver( (createErrorCallback_t)&fakeCreateErrorCallback,
                                                 (logCallback_t)&fakeLogCallback, NULL, NULL );
    EXPECT_EQ( ERROR_NONE, errorInfo._errorCode );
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

        EXPECT_EQ( ERROR_TIMEOUT, errorInfo._errorCode );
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

TEST_F( MutexDriverTest, ExtraIrqExitDoesNotUnderflow )
{
    IRQ_EXIT();
    IRQ_EXIT();
    EXPECT_EQ( 0U, irqNestingDepth() );
}

/*****************************************************************************
 * mutexLock() / mutexTryLock() forbidden from interrupt context
 ****************************************************************************/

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

TEST_F( MutexDriverTest, TryLockFromInterruptContextIsRejected )
{
    ASSERT_EQ( ERROR_NONE, initValid()._errorCode );

    sMutex_t mutex;
    bool acquired = false;
    ASSERT_EQ( ERROR_NONE, mutexInit( &mutex )._errorCode );

    IRQ_ENTER( 5U );
    sErrorCompact_t errorInfo = mutexTryLock( &mutex, &acquired );
    IRQ_EXIT();

    EXPECT_EQ( ERROR_MUTEX_LOCK_FROM_INTERRUPT_CONTEXT, errorInfo._errorCode );

    (void)mutexDestroy( &mutex );
}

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
