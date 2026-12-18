#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/kheap.h>
#include <plurality/kstack.h>
#include <plurality/print.h>
#include <plurality/safepoint.h>
#include <plurality/sched.h>
#include <plurality/smp.h>
#include <plurality/spinlock.h>
#include <plurality/time.h>
#include <plurality/x86_64/apic.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

void context_switch(uint64_t *save_rsp, uint64_t load_rsp);
void thread_entry_trampoline(void);
__attribute__((noreturn)) void thread_start(void);

/* Every thread except the idle ones: safepoint_wait walks it. irqsave */
static struct spinlock threads_lock = SPINLOCK_INIT;
static struct thread *all_threads;
static uint64_t next_thread_id = 1;
static uint32_t next_cpu;

static uint64_t safepoint_epoch;

/* Run queues; the caller holds cpu->queue_lock with interrupts disabled */

static void enqueue(struct cpu *cpu, struct thread *thread)
{
    thread->next = NULL;
    int priority = thread->priority;
    if(cpu->ready_tail[priority] == NULL)
    {
        cpu->ready_head[priority] = thread;
    }
    else
    {
        cpu->ready_tail[priority]->next = thread;
    }
    cpu->ready_tail[priority] = thread;
}

static struct thread *dequeue(struct cpu *cpu)
{
    for(int priority = THREAD_PRIORITY_COUNT - 1; priority >= 0; priority--)
    {
        struct thread *thread = cpu->ready_head[priority];
        if(thread != NULL)
        {
            cpu->ready_head[priority] = thread->next;
            if(cpu->ready_head[priority] == NULL)
            {
                cpu->ready_tail[priority] = NULL;
            }
            thread->next = NULL;
            return thread;
        }
    }
    return NULL;
}

static bool ready_at_least(struct cpu *cpu, int priority)
{
    for(int level = THREAD_PRIORITY_COUNT - 1; level >= priority; level--)
    {
        if(cpu->ready_head[level] != NULL)
        {
            return true;
        }
    }
    return false;
}

static void add_sleeper(struct cpu *cpu, struct thread *thread)
{
    thread->sleep_next = cpu->sleepers;
    cpu->sleepers = thread;
    thread->in_sleepers = true;
}

static void remove_sleeper(struct cpu *cpu, struct thread *thread)
{
    struct thread **link = &cpu->sleepers;
    while(*link != thread)
    {
        link = &(*link)->sleep_next;
    }
    *link = thread->sleep_next;
    thread->in_sleepers = false;
}

/* The thread should run before the current one of its CPU */
static bool preempts(struct cpu *cpu, struct thread *thread)
{
    struct thread *running = cpu->current;
    return running == NULL || running == cpu->idle || thread->priority > running->priority;
}

/* After every switch, on the new thread: what had to wait until the old one was off its stack */
static void finish_switch(void)
{
    struct cpu *cpu = cpu_current();
    struct thread *prev = cpu->switch_prev;
    cpu->switch_prev = NULL;
    if(prev != NULL && prev->state == THREAD_DEAD)
    {
        /* Only now may the joiner free its stack */
        event_signal(&prev->exited);
    }
}

/* Picks the next thread of this CPU and switches to it. The current thread must already be in its new state */
static void schedule(void)
{
    uint64_t flags = interrupts_save();
    struct cpu *cpu = cpu_current();
    if(cpu->preempt_count != 0)
    {
        panic("sched: switch with preemption disabled (a spinlock held or inside an object access)");
    }
    struct thread *prev = cpu->current;

    spinlock_acquire_raw(&cpu->queue_lock);
    if(prev->state == THREAD_RUNNING && prev != cpu->idle)
    {
        /* Preempted or yielding: to the end of its queue. A woken thread (READY) is in the queue already */
        prev->state = THREAD_READY;
        enqueue(cpu, prev);
    }
    struct thread *next = dequeue(cpu);
    if(next == NULL)
    {
        next = cpu->idle;
    }
    next->state = THREAD_RUNNING;
    cpu->need_resched = 0;
    cpu->quantum_left = SCHED_QUANTUM_TICKS;
    spinlock_release_raw(&cpu->queue_lock);

    if(next != prev)
    {
        cpu->context_switches++;
        __atomic_store_n(&prev->running, false, __ATOMIC_RELEASE);
        /*
         * Sequentially consistent: the mutator's later loads of handle words must not pass this store, or the GC could
         * see it not running and the mutator miss what the GC wrote before the epoch (safepoint_wait)
         */
        __atomic_store_n(&next->running, true, __ATOMIC_SEQ_CST);
        cpu->current = next;
        cpu->switch_prev = prev;
        context_switch(&prev->saved_rsp, next->saved_rsp);
        finish_switch();
    }
    interrupts_restore(flags);
}

void scheduler_preempt(void)
{
    struct cpu *cpu = cpu_current();
    if(!interrupts_enabled() || cpu->preempt_count != 0)
    {
        /* Stays pending: the next preemption point takes it */
        return;
    }
    if(cpu->current == NULL)
    {
        cpu->need_resched = 0;
        return;
    }
    schedule();
}

/* Makes a blocked thread ready on its CPU, and tells that CPU if it should switch */
static void wake(struct thread *thread)
{
    struct cpu *cpu = thread->cpu;
    uint64_t flags = spinlock_lock_irqsave(&cpu->queue_lock);
    bool woken = thread->state == THREAD_BLOCKED;
    if(woken)
    {
        if(thread->in_sleepers)
        {
            remove_sleeper(cpu, thread);
        }
        thread->state = THREAD_READY;
        enqueue(cpu, thread);
        if(preempts(cpu, thread))
        {
            __atomic_store_n(&cpu->need_resched, 1, __ATOMIC_RELEASE);
        }
    }
    spinlock_release_raw(&cpu->queue_lock);
    if(woken && cpu != cpu_current())
    {
        /* Wakes an idle CPU out of hlt, or preempts its thread */
        apic_send_ipi(cpu->apic_id, VECTOR_RESCHEDULE);
    }
    interrupts_restore(flags);
}

static void reschedule_interrupt(struct interrupt_frame *frame)
{
    (void)frame;
    apic_eoi();
    struct cpu *cpu = cpu_current();
    if(cpu->current != NULL && cpu->need_resched != 0 && cpu->preempt_count == 0)
    {
        schedule();
    }
}

void sched_tick(void)
{
    struct cpu *cpu = cpu_current();
    struct thread *current = cpu->current;
    if(current == NULL)
    {
        return;
    }
    uint64_t now = time_now_ns();
    spinlock_acquire_raw(&cpu->queue_lock);
    struct thread **link = &cpu->sleepers;
    while(*link != NULL)
    {
        struct thread *sleeper = *link;
        if(sleeper->wake_time <= now)
        {
            *link = sleeper->sleep_next;
            sleeper->in_sleepers = false;
            sleeper->state = THREAD_READY;
            enqueue(cpu, sleeper);
            if(preempts(cpu, sleeper))
            {
                cpu->need_resched = 1;
            }
        }
        else
        {
            link = &sleeper->sleep_next;
        }
    }
    if(cpu->quantum_left > 0)
    {
        cpu->quantum_left--;
    }
    if(cpu->quantum_left == 0 && current != cpu->idle && ready_at_least(cpu, current->priority))
    {
        cpu->need_resched = 1;
    }
    spinlock_release_raw(&cpu->queue_lock);
    if(cpu->need_resched != 0 && cpu->preempt_count == 0)
    {
        schedule();
    }
}

static void add_to_all(struct thread *thread)
{
    uint64_t flags = spinlock_lock_irqsave(&threads_lock);
    thread->id = next_thread_id++;
    thread->all_next = all_threads;
    all_threads = thread;
    spinlock_unlock_irqrestore(&threads_lock, flags);
}

static void remove_from_all(struct thread *thread)
{
    uint64_t flags = spinlock_lock_irqsave(&threads_lock);
    struct thread **link = &all_threads;
    while(*link != thread)
    {
        link = &(*link)->all_next;
    }
    *link = thread->all_next;
    spinlock_unlock_irqrestore(&threads_lock, flags);
}

static void copy_name(struct thread *thread, const char *name)
{
    size_t index = 0;
    for(; name[index] != '\0' && index + 1 < sizeof(thread->name); index++)
    {
        thread->name[index] = name[index];
    }
    thread->name[index] = '\0';
}

/* A thread structure with a stack prepared so that the first switch to it enters thread_start */
static struct thread *new_thread(const char *name, void (*entry)(void *argument), void *argument,
    enum thread_priority priority, struct cpu *cpu, uint32_t flags)
{
    struct thread *thread = kzalloc(sizeof(struct thread));
    if(thread == NULL)
    {
        panic("sched: no memory for a thread");
    }
    copy_name(thread, name);
    thread->entry = entry;
    thread->argument = argument;
    thread->priority = priority;
    thread->cpu = cpu;
    thread->flags = flags;
    thread->exited = (struct event)EVENT_INIT;
    thread->stack_top = kernel_stack_allocate();

    /*
     * The frame context_switch pops: six callee-saved registers, then the return address. After the "ret" the stack
     * pointer is 16-aligned, as before a call
     */
    uint64_t *stack = (uint64_t *)(thread->stack_top - 16);
    *--stack = (uint64_t)thread_entry_trampoline;
    for(int index = 0; index < 6; index++)
    {
        *--stack = 0;
    }
    thread->saved_rsp = (uint64_t)stack;
    return thread;
}

void thread_start(void)
{
    finish_switch();
    interrupts_enable();
    struct thread *thread = thread_current();
    thread->entry(thread->argument);
    thread_exit();
}

struct thread *thread_create(const char *name, void (*entry)(void *argument), void *argument,
    enum thread_priority priority, uint32_t cpu_index, uint32_t flags)
{
    uint32_t count = cpu_count();
    if(cpu_index == THREAD_ANY_CPU)
    {
        cpu_index = __atomic_fetch_add(&next_cpu, 1, __ATOMIC_RELAXED) % count;
    }
    if(cpu_index >= count)
    {
        panic("sched: thread %s for CPU %u, only %u online", name, cpu_index, count);
    }
    struct thread *thread = new_thread(name, entry, argument, priority, cpu_get(cpu_index), flags);
    thread->state = THREAD_BLOCKED;
    thread->safepoint_epoch = __atomic_load_n(&safepoint_epoch, __ATOMIC_ACQUIRE);
    add_to_all(thread);
    wake(thread);
    return thread;
}

void thread_join(struct thread *thread)
{
    if(thread == thread_current())
    {
        panic("sched: thread %s joins itself", thread->name);
    }
    event_wait(&thread->exited);
    kernel_stack_free(thread->stack_top);
    kfree(thread);
}

void thread_exit(void)
{
    struct thread *thread = thread_current();
    remove_from_all(thread);
    interrupts_disable();
    struct cpu *cpu = cpu_current();
    spinlock_acquire_raw(&cpu->queue_lock);
    thread->state = THREAD_DEAD;
    spinlock_release_raw(&cpu->queue_lock);
    schedule();
    panic("sched: a dead thread was scheduled");
}

void thread_yield(void)
{
    schedule();
}

void thread_sleep_ns(uint64_t nanoseconds)
{
    uint64_t flags = interrupts_save();
    struct cpu *cpu = cpu_current();
    struct thread *thread = cpu->current;
    thread->wake_time = time_now_ns() + nanoseconds;
    spinlock_acquire_raw(&cpu->queue_lock);
    thread->state = THREAD_BLOCKED;
    add_sleeper(cpu, thread);
    spinlock_release_raw(&cpu->queue_lock);
    schedule();
    interrupts_restore(flags);
}

void event_wait(struct event *event)
{
    uint64_t flags = spinlock_lock_irqsave(&event->lock);
    if(event->set)
    {
        spinlock_unlock_irqrestore(&event->lock, flags);
        return;
    }
    struct thread *thread = thread_current();
    thread->wait_next = event->waiters;
    event->waiters = thread;
    /* Blocked before the event lock is released: a signal in between finds it blocked and wakes it */
    spinlock_acquire_raw(&thread->cpu->queue_lock);
    thread->state = THREAD_BLOCKED;
    spinlock_release_raw(&thread->cpu->queue_lock);
    spinlock_release_raw(&event->lock);
    schedule();
    interrupts_restore(flags);
}

void event_signal(struct event *event)
{
    uint64_t flags = spinlock_lock_irqsave(&event->lock);
    event->set = true;
    struct thread *waiter = event->waiters;
    event->waiters = NULL;
    spinlock_release_raw(&event->lock);
    while(waiter != NULL)
    {
        struct thread *next = waiter->wait_next;
        wake(waiter);
        waiter = next;
    }
    interrupts_restore(flags);
}

bool waitqueue_wait(struct waitqueue *queue, bool (*condition)(void *argument), void *argument, uint64_t timeout_ns)
{
    uint64_t deadline = timeout_ns == 0 ? 0 : time_now_ns() + timeout_ns;
    for(;;)
    {
        uint64_t flags = spinlock_lock_irqsave(&queue->lock);
        if(condition(argument))
        {
            spinlock_unlock_irqrestore(&queue->lock, flags);
            return true;
        }
        if(deadline != 0 && time_now_ns() >= deadline)
        {
            spinlock_unlock_irqrestore(&queue->lock, flags);
            return false;
        }
        struct thread *thread = thread_current();
        struct cpu *cpu = thread->cpu;
        thread->wait_condition = condition;
        thread->wait_argument = argument;
        thread->wait_next = queue->waiters;
        queue->waiters = thread;
        spinlock_acquire_raw(&cpu->queue_lock);
        thread->state = THREAD_BLOCKED;
        if(deadline != 0)
        {
            thread->wake_time = deadline;
            add_sleeper(cpu, thread);
        }
        spinlock_release_raw(&cpu->queue_lock);
        spinlock_release_raw(&queue->lock);
        schedule();

        /* Woken by the timeout: still in the queue */
        spinlock_acquire_raw(&queue->lock);
        struct thread **link = &queue->waiters;
        while(*link != NULL && *link != thread)
        {
            link = &(*link)->wait_next;
        }
        if(*link == thread)
        {
            *link = thread->wait_next;
        }
        spinlock_release_raw(&queue->lock);
        interrupts_restore(flags);
    }
}

void waitqueue_wake_all(struct waitqueue *queue)
{
    /* Wakes under the queue lock: a waiter that timed out removes itself under it too, so the list stays whole */
    uint64_t flags = spinlock_lock_irqsave(&queue->lock);
    struct thread **link = &queue->waiters;
    while(*link != NULL)
    {
        struct thread *waiter = *link;
        if(!waiter->wait_condition(waiter->wait_argument))
        {
            link = &waiter->wait_next;
            continue;
        }
        *link = waiter->wait_next;
        wake(waiter);
    }
    spinlock_unlock_irqrestore(&queue->lock, flags);
}

static void idle_loop(void *argument)
{
    (void)argument;
    for(;;)
    {
        interrupts_disable();
        struct cpu *cpu = cpu_current();
        if(ready_at_least(cpu, THREAD_PRIORITY_NORMAL))
        {
            schedule();
        }
        else
        {
            /* "sti; hlt": a wakeup IPI between the check and the halt is not lost */
            cpu_wait_for_interrupt();
        }
    }
}

/* The calling context as a running thread of this CPU */
static struct thread *adopt_current_context(const char *name, struct cpu *cpu)
{
    struct thread *thread = kzalloc(sizeof(struct thread));
    if(thread == NULL)
    {
        panic("sched: no memory for a thread");
    }
    copy_name(thread, name);
    thread->cpu = cpu;
    thread->state = THREAD_RUNNING;
    thread->running = true;
    thread->stack_top = cpu->kernel_stack_top;
    thread->exited = (struct event)EVENT_INIT;
    return thread;
}

void sched_init_boot(void)
{
    interrupt_register(VECTOR_RESCHEDULE, reschedule_interrupt);
    struct cpu *cpu = cpu_current();
    struct thread *kmain = adopt_current_context("kmain", cpu);
    add_to_all(kmain);
    cpu->idle = new_thread("idle0", idle_loop, NULL, THREAD_PRIORITY_NORMAL, cpu, 0);
    cpu->quantum_left = SCHED_QUANTUM_TICKS;
    /* Last: the timer starts scheduling once the CPU has a current thread */
    __atomic_store_n(&cpu->current, kmain, __ATOMIC_RELEASE);
}

void sched_run_idle(void)
{
    struct cpu *cpu = cpu_current();
    struct thread *idle = adopt_current_context("idle", cpu);
    cpu->idle = idle;
    cpu->quantum_left = SCHED_QUANTUM_TICKS;
    __atomic_store_n(&cpu->current, idle, __ATOMIC_RELEASE);
    idle_loop(NULL);
    __builtin_unreachable();
}

void safepoint_poll(void)
{
    struct thread *thread = thread_current();
    __atomic_store_n(&thread->safepoint_epoch, __atomic_load_n(&safepoint_epoch, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

void safepoint_park(void)
{
    safepoint_poll();
    __atomic_store_n(&thread_current()->safepoint_parked, true, __ATOMIC_SEQ_CST);
}

void safepoint_unpark(void)
{
    /* Dekker with safepoint_wait: the GC advances the epoch, then reads the flag. If it saw the flag set, the poll
     * below sees its epoch */
    __atomic_store_n(&thread_current()->safepoint_parked, false, __ATOMIC_SEQ_CST);
    safepoint_poll();
}

uint64_t safepoint_epoch_advance(void)
{
    return __atomic_add_fetch(&safepoint_epoch, 1, __ATOMIC_SEQ_CST);
}

/* A mutator that has not polled the epoch and is running */
static bool blocks_safepoint(const struct thread *thread, uint64_t epoch)
{
    return (thread->flags & THREAD_MUTATOR) != 0
        && !__atomic_load_n(&thread->safepoint_parked, __ATOMIC_SEQ_CST)
        && __atomic_load_n(&thread->safepoint_epoch, __ATOMIC_ACQUIRE) < epoch
        && __atomic_load_n(&thread->running, __ATOMIC_SEQ_CST);
}

void safepoint_wait(uint64_t epoch)
{
    for(;;)
    {
        bool waiting = false;
        uint64_t flags = spinlock_lock_irqsave(&threads_lock);
        for(struct thread *thread = all_threads; thread != NULL && !waiting; thread = thread->all_next)
        {
            waiting = blocks_safepoint(thread, epoch);
        }
        spinlock_unlock_irqrestore(&threads_lock, flags);
        if(!waiting)
        {
            return;
        }
        cpu_pause();
    }
}
