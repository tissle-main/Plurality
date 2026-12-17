#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <plurality/io.h>

/*
 * Test-and-test-and-set spinlocks for short sections of the kernel, and the preemption counter they use.
 *
 * spinlock_lock disables preemption on the CPU (a per-CPU counter, one instruction through GS) but not interrupts:
 * a holder is never switched out, so a waiter on another CPU waits only for the section, and interrupt handlers still
 * run (smp_call_others is served while a CPU spins). Interrupt handlers must not take such a lock.
 *
 * spinlock_lock_irqsave also disables interrupts: for state that interrupt handlers share (run queues, events).
 *
 * The counter must be zero when a thread blocks or yields; the scheduler panics otherwise. A preemption that came while
 * it was nonzero happens when it drops to zero. Needs the GS base: nothing may lock before cpu_init_boot
 */

/* Offsets in struct cpu (smp.h checks them) */
#define CPU_PREEMPT_COUNT_OFFSET 16
#define CPU_NEED_RESCHED_OFFSET 20

struct spinlock
{
    volatile bool locked;
};

#define SPINLOCK_INIT { .locked = false }

/* The scheduler's preemption point (sched.c): switches if a switch is pending and allowed */
void scheduler_preempt(void);

static inline void spinlock_acquire_raw(struct spinlock *lock)
{
    while(__atomic_exchange_n(&lock->locked, true, __ATOMIC_ACQUIRE))
    {
        while(__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
        {
            cpu_pause();
        }
    }
}

static inline void spinlock_release_raw(struct spinlock *lock)
{
    __atomic_store_n(&lock->locked, false, __ATOMIC_RELEASE);
}

static inline uint32_t preempt_pending(void)
{
    uint32_t pending;
    __asm__ volatile("movl %%gs:%c1, %0" : "=r"(pending) : "i"(CPU_NEED_RESCHED_OFFSET) : "memory");
    return pending;
}

static inline void preempt_disable(void)
{
    __asm__ volatile("incl %%gs:%c0" : : "i"(CPU_PREEMPT_COUNT_OFFSET) : "memory", "cc");
}

static inline void preempt_enable(void)
{
    uint8_t zero;
    __asm__ volatile("decl %%gs:%c1; setz %0" : "=q"(zero) : "i"(CPU_PREEMPT_COUNT_OFFSET) : "memory", "cc");
    if(zero && preempt_pending() != 0)
    {
        scheduler_preempt();
    }
}

/* Saves RFLAGS and disables interrupts */
static inline uint64_t interrupts_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

/* Restores the interrupt flag; if that enables interrupts, a pending preemption happens */
static inline void interrupts_restore(uint64_t flags)
{
    if((flags & ((uint64_t)1 << 9)) != 0)
    {
        __asm__ volatile("sti" : : : "memory");
        if(preempt_pending() != 0)
        {
            scheduler_preempt();
        }
    }
}

static inline void spinlock_lock(struct spinlock *lock)
{
    preempt_disable();
    spinlock_acquire_raw(lock);
}

static inline void spinlock_unlock(struct spinlock *lock)
{
    spinlock_release_raw(lock);
    preempt_enable();
}

static inline uint64_t spinlock_lock_irqsave(struct spinlock *lock)
{
    uint64_t flags = interrupts_save();
    spinlock_acquire_raw(lock);
    return flags;
}

static inline void spinlock_unlock_irqrestore(struct spinlock *lock, uint64_t flags)
{
    spinlock_release_raw(lock);
    interrupts_restore(flags);
}
