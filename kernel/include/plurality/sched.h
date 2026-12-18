#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <plurality/smp.h>
#include <plurality/spinlock.h>

/*
 * Kernel threads and the scheduler. Every CPU has its own run queues, one per priority, round-robin inside a priority;
 * a higher priority preempts a lower one at once. Threads stay on the CPU they were created on (no migration yet).
 * The timer preempts a thread after SCHED_QUANTUM_TICKS ticks, unless preemption is disabled (a spinlock held, or an
 * object access, safepoint.h): then the switch waits until it is enabled again.
 *
 * Threads are joined to free them; a thread that is never joined keeps its stack and structure
 */

enum thread_priority
{
    THREAD_PRIORITY_NORMAL = 0,
    THREAD_PRIORITY_HIGH = 1,       /* the GC thread */
};

enum thread_state
{
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,     /* waits for an event or sleeps */
    THREAD_DEAD,
};

/* A mutator of HandleGC: the GC waits for it at safepoints (safepoint.h) */
#define THREAD_MUTATOR 1u

#define THREAD_ANY_CPU UINT32_MAX
#define SCHED_QUANTUM_TICKS 5

/* One-shot event: once signaled, every waiter and every later wait passes */
struct event
{
    struct spinlock lock;
    bool set;
    struct thread *waiters;
};

#define EVENT_INIT { .lock = SPINLOCK_INIT, .set = false, .waiters = NULL }

struct thread
{
    uint64_t saved_rsp;             /* while switched out */
    struct thread *next;            /* run queue */
    struct thread *sleep_next;      /* sleepers of its CPU */
    struct thread *wait_next;       /* waiters of an event or a wait queue */
    bool (*wait_condition)(void *argument);     /* waitqueue_wait: what the waker checks */
    void *wait_argument;
    bool in_sleepers;
    struct thread *all_next;        /* every thread except the idle ones */
    struct cpu *cpu;
    enum thread_state state;
    enum thread_priority priority;
    uint32_t flags;
    uint64_t id;
    uint64_t wake_time;             /* sleeping: time_now_ns to wake at */
    void (*entry)(void *argument);
    void *argument;
    uint64_t stack_top;
    bool running;                   /* on its CPU now; read by safepoint_wait */
    bool safepoint_parked;          /* safepoint_park */
    uint64_t safepoint_epoch;       /* the last epoch it polled */
    struct event exited;
    char name[24];
};

/* The calling context of the boot CPU becomes the thread "kmain"; each CPU gets an idle thread */
void sched_init_boot(void);

/* The calling context of a started CPU becomes its idle thread */
__attribute__((noreturn)) void sched_run_idle(void);

/* Called by the timer interrupt of every CPU */
void sched_tick(void);

/* A new ready thread on the CPU with the index (THREAD_ANY_CPU: the CPUs in turn). Panics if memory runs out */
struct thread *thread_create(const char *name, void (*entry)(void *argument), void *argument,
    enum thread_priority priority, uint32_t cpu_index, uint32_t flags);

/* Waits for the thread to exit and frees it */
void thread_join(struct thread *thread);

__attribute__((noreturn)) void thread_exit(void);
void thread_yield(void);

/* Blocks for at least the time; wakes on a timer tick (1 ms resolution) */
void thread_sleep_ns(uint64_t nanoseconds);

static inline struct thread *thread_current(void)
{
    return cpu_current()->current;
}

void event_wait(struct event *event);
void event_signal(struct event *event);

/* Threads waiting for a condition that other threads change, then wake the queue */
struct waitqueue
{
    struct spinlock lock;
    struct thread *waiters;
};

#define WAITQUEUE_INIT { .lock = SPINLOCK_INIT, .waiters = NULL }

/*
 * Waits until condition(argument) is true or the timeout passes (0 = no timeout); returns the condition. The condition
 * is checked under the queue lock with interrupts disabled, by the waiter and by the waker: it must only read memory,
 * and the argument must stay valid while the thread waits. Whoever makes it true wakes the queue after the change
 */
bool waitqueue_wait(struct waitqueue *queue, bool (*condition)(void *argument), void *argument, uint64_t timeout_ns);

/*
 * Wakes the waiters whose condition is true now; the others keep waiting. A wakeup of a thread on another CPU is an
 * IPI, which the waker pays: a waiter that would only check its condition and sleep again is not woken
 */
void waitqueue_wake_all(struct waitqueue *queue);
