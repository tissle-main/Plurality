#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/spinlock.h>
#include <plurality/x86_64/gdt.h>

/*
 * CPUs. Every CPU has a struct cpu, reached through the GS base: the kernel's counterpart of the hardware thread of
 * HandleGC (HardwareThread), which will hang off it. The boot CPU has index 0; the others are numbered in the order
 * Limine lists them
 */

#define MAX_CPUS 64
#define THREAD_PRIORITY_COUNT 2

struct thread;

struct cpu
{
    struct cpu *self;               /* %gs:0, so cpu_current is one load */
    uint64_t kernel_stack_top;      /* offset 8: read by the AP trampoline (smp.S) */
    uint32_t preempt_count;         /* offset 16: spinlocks and object accesses held (spinlock.h) */
    uint32_t need_resched;          /* offset 20: a switch is pending */
    uint32_t index;
    uint32_t apic_id;
    uint64_t ticks;                 /* timer ticks of this CPU; written only by it */
    bool online;

    /* Scheduler (sched.c). Threads stay on their CPU: only it takes threads from its queues */
    struct thread *current;
    struct thread *idle;
    struct thread *switch_prev;     /* the thread switched away from, for the code after the switch */
    struct spinlock queue_lock;     /* irqsave: the timer and wakeups from other CPUs use the queues */
    struct thread *ready_head[THREAD_PRIORITY_COUNT];
    struct thread *ready_tail[THREAD_PRIORITY_COUNT];
    struct thread *sleepers;
    uint32_t quantum_left;
    uint64_t context_switches;

    struct gdt_cpu gdt;
};

_Static_assert(offsetof(struct cpu, kernel_stack_top) == 8, "the AP trampoline reads the stack top at offset 8");
_Static_assert(offsetof(struct cpu, preempt_count) == CPU_PREEMPT_COUNT_OFFSET, "spinlock.h reads the counter");
_Static_assert(offsetof(struct cpu, need_resched) == CPU_NEED_RESCHED_OFFSET, "spinlock.h reads the flag");

static inline struct cpu *cpu_current(void)
{
    struct cpu *cpu;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

/* Sets up the boot CPU: its GDT and TSS, and the GS base. First thing in kmain */
void cpu_init_boot(void);

/* Records the kernel stack of the boot CPU (it switches to one after vmm_init) */
void cpu_set_boot_stack(uint64_t stack_top);

/*
 * Starts every other CPU that Limine reports and waits until each is online: on the kernel's page tables and its own
 * stack, with its local APIC and timer running and interrupts enabled. Must run before the bootloader memory is
 * reclaimed: the parked CPUs and the response live in it. Also checks that the TSC agrees between the CPUs
 */
void smp_start(const struct limine_mp_response *response);

/* CPUs online */
uint32_t cpu_count(void);
struct cpu *cpu_get(uint32_t index);

/*
 * Runs function(argument) on every other online CPU, in its interrupt handler, and waits until all are done.
 * The function must not take locks or print. The caller must have interrupts enabled once other CPUs are online:
 * two CPUs calling at once would otherwise wait for each other
 */
void smp_call_others(void (*function)(void *argument), void *argument);

/* Largest amount the TSC of one CPU was seen behind another's during smp_start, in cycles; 0 = synchronized */
uint64_t smp_tsc_skew(void);
