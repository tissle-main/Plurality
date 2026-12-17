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
 * Built with -DPLURALITY_CRASH_TEST=N ("make test-crash"): crashes on purpose, to check that the kernel prints the dump
 * and stops instead of rebooting. 1: an unexpected #UD. 2: a page fault on an unmapped stack, which the CPU cannot
 * deliver on that stack: a double fault, handled on its own IST stack. 3: a double free of a physical frame
 */
void selftest_crash(int kind);
