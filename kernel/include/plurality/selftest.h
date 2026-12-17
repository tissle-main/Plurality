#pragma once

/*
 * Self-tests run on every boot, before anything depends on the tested parts. A failed check panics,
 * so "make test" sees it in the serial log
 */

/* Raises recoverable exceptions and checks that the handler sees the right vector, error code and address */
void selftest_exceptions(void);

/*
 * Takes every free frame, 4 KiB and then 2 MiB, writes into each, checks that they are owned, aligned and distinct,
 * and returns them: the free count must come back exactly
 */
void selftest_pmm(void);

/*
 * Page tables: permissions of the kernel sections (text not writable, data not executable), the unmapped null page,
 * the direct map, commit and decommit of 4 KiB and 2 MiB pages in the HandleGC spaces, the kernel stack
 */
void selftest_vmm(void);

/* Kernel heap: size classes, reuse, poisoning, large allocations with guard pages; ksnprintf */
void selftest_kheap(void);

/* Time: monotonic, sleep, the tick against the TSC. Runs with interrupts enabled */
void selftest_time(void);

/* Other CPUs: online with their own ticks, calls to them, TLB shootdown seen by them */
void selftest_smp(void);

/*
 * Threads: run and join on every CPU, preemption by the timer, sleep, a high priority preempting at once, no preemption
 * inside an object access, safepoints that do not wait for mutators which are not running
 */
void selftest_sched(void);

/*
 * HandleGC: init and shutdown, allocation and the handles of a chunk, the handle protocol, evacuation, compaction and
 * decommit on the boot thread as the GC; then mutators on every CPU against the GC thread, with the invariants checked
 */
void selftest_handlegc(void);

/*
 * Built with -DPLURALITY_CRASH_TEST=N ("make test-crash"): crashes on purpose, to check that the kernel prints the dump
 * and stops instead of rebooting. 1: an unexpected #UD. 2: a page fault on an unmapped stack, which the CPU cannot
 * deliver on that stack: a double fault, handled on its own IST stack. 3: a double free of a physical frame. 4: an overflow of the kernel stack
 * into its guard page, again a double fault. 5: a double free in the kernel heap.
 * 6: an interrupt vector without a handler.
 * 7: a thread yields while it holds a spinlock
 */
void selftest_crash(int kind);
