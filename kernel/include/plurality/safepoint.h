#pragma once

#include <stdint.h>

#include <plurality/spinlock.h>

/*
 * Safepoints of HandleGC, with the scheduler's help.
 *
 * An object access (ObjectAccessor.Begin .. End in the prototype) disables preemption on the CPU: the timer never
 * switches a mutator out between Begin and End, so a mutator that is not running is always at a safepoint. The GC then
 * waits only for the mutators that are running on some CPU, until each polls. In the prototype under Windows the GC
 * waited for preempted mutators for whole quanta of the OS: the main source of its latency tail.
 *
 * An object access must be short and must not block (the scheduler panics if it does). Accesses nest
 */

static inline void object_access_begin(void)
{
    preempt_disable();
}

static inline void object_access_end(void)
{
    preempt_enable();
}

/* The mutator reached a safepoint: it has seen every epoch up to the current one */
void safepoint_poll(void);

/*
 * The mutator is idle (holds no object addresses) and the GC does not wait for it even while it runs, until unpark.
 * Park polls first; unpark polls after clearing the flag. No object access may be open while parked
 */
void safepoint_park(void);
void safepoint_unpark(void);

/* GC: starts a new epoch and returns it */
uint64_t safepoint_epoch_advance(void);

/*
 * GC: waits until every mutator thread has polled the epoch or is not running. Spins: a mutator on another CPU polls
 * soon, and one on the GC's own CPU is not running while the GC waits
 */
void safepoint_wait(uint64_t epoch);
