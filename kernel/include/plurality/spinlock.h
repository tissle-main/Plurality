#pragma once

#include <stdbool.h>

#include <plurality/io.h>

/*
 * Test-and-test-and-set spinlock for short sections of the kernel. Does not touch the interrupt flag, so an interrupt
 * handler must never take one. A CPU that waits here keeps taking interrupts: calls from other CPUs
 * (smp_call_others) are served while it spins. The variant that disables interrupts comes with the scheduler
 */
struct spinlock
{
    volatile bool locked;
};

#define SPINLOCK_INIT { .locked = false }

static inline void spinlock_lock(struct spinlock *lock)
{
    while(__atomic_exchange_n(&lock->locked, true, __ATOMIC_ACQUIRE))
    {
        while(__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
        {
            cpu_pause();
        }
    }
}

static inline void spinlock_unlock(struct spinlock *lock)
{
    __atomic_store_n(&lock->locked, false, __ATOMIC_RELEASE);
}
