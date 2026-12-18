/** ***********************************************
 * @file zephyrKernelSim.c (unit tests only)
 * @brief Desktop implementation of the Zephyr calls in zephyr/kernel.h. See
 *        that header for what is and isn't simulated.
 * @author Anthony Garza
 * @copyright All rights reserved 2026
*************************************************/
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <errno.h>
#include "commonMacros.h"
#include "zephyr/kernel.h"

#if defined( _WIN32 )
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

int k_sem_init( struct k_sem * sem, unsigned int initialCount, unsigned int limit )
{
    sem->simHandle = CreateSemaphore( NULL, (LONG)initialCount, (LONG)limit, NULL );
    return ( ( sem->simHandle != NULL ) ? 0 : -ENOMEM );
}

int k_sem_take( struct k_sem * sem, k_timeout_t timeout )
{
    DWORD const waitMs = ( timeout.ms < 0 ) ? INFINITE : (DWORD)timeout.ms;
    DWORD const result = WaitForSingleObject( (HANDLE)sem->simHandle, waitMs );
    int retValue = 0;

    if( result != WAIT_OBJECT_0 )
    {
        retValue = ( timeout.ms == 0 ) ? -EBUSY : -EAGAIN;
    }
    return ( retValue );
}

void k_sem_give( struct k_sem * sem )
{
    /* Like Zephyr, giving a semaphore already at its limit does nothing. */
    (void)ReleaseSemaphore( (HANDLE)sem->simHandle, 1, NULL );
}

k_tid_t k_current_get( void )
{
    return ( (k_tid_t)(uintptr_t)GetCurrentThreadId() );
}

#else /* POSIX */
#include <pthread.h>
#include <time.h>

typedef struct
{
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned int count;
    unsigned int limit;
} sSimSem_t;

int k_sem_init( struct k_sem * sem, unsigned int initialCount, unsigned int limit )
{
    sSimSem_t * const simSem = (sSimSem_t *)malloc( sizeof( sSimSem_t ) );
    int retValue = -ENOMEM;

    if( simSem != NULL )
    {
        (void)pthread_mutex_init( &simSem->lock, NULL );
        (void)pthread_cond_init( &simSem->changed, NULL );
        simSem->count = initialCount;
        simSem->limit = limit;
        sem->simHandle = simSem;
        retValue = 0;
    }
    return ( retValue );
}

int k_sem_take( struct k_sem * sem, k_timeout_t timeout )
{
    sSimSem_t * const simSem = (sSimSem_t *)sem->simHandle;
    struct timespec deadline;
    int waitResult = 0;
    int retValue = 0;

    if( timeout.ms > 0 )
    {
        (void)clock_gettime( CLOCK_REALTIME, &deadline );
        deadline.tv_sec += (time_t)( timeout.ms / 1000 );
        deadline.tv_nsec += (long)( timeout.ms % 1000 ) * 1000000L;
        if( deadline.tv_nsec >= 1000000000L )
        {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    (void)pthread_mutex_lock( &simSem->lock );
    while( ( simSem->count == 0U ) && ( waitResult == 0 ) && ( timeout.ms != 0 ) )
    {
        waitResult = ( timeout.ms < 0 ) ? pthread_cond_wait( &simSem->changed, &simSem->lock )
                                        : pthread_cond_timedwait( &simSem->changed, &simSem->lock, &deadline );
    }
    if( simSem->count > 0U )
    {
        simSem->count--;
    }
    else
    {
        retValue = ( timeout.ms == 0 ) ? -EBUSY : -EAGAIN;
    }
    (void)pthread_mutex_unlock( &simSem->lock );

    return ( retValue );
}

void k_sem_give( struct k_sem * sem )
{
    sSimSem_t * const simSem = (sSimSem_t *)sem->simHandle;

    (void)pthread_mutex_lock( &simSem->lock );
    if( simSem->count < simSem->limit )
    {
        simSem->count++;
    }
    (void)pthread_cond_signal( &simSem->changed );
    (void)pthread_mutex_unlock( &simSem->lock );
}

k_tid_t k_current_get( void )
{
    return ( (k_tid_t)(uintptr_t)pthread_self() );
}
#endif

bool k_is_in_isr( void )
{
    /* Desktop tests simulate interrupts with IRQ_ENTER()/IRQ_EXIT(). */
    return ( irqNestingDepth() > 0U );
}
