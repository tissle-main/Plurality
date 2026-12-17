#pragma once

#include <stdint.h>

/*
 * Kernel stacks in their own region (layout.h): KERNEL_STACK_SIZE of committed memory with an unmapped guard page
 * below it, so an overflow faults instead of overwriting the memory below. The fault cannot be delivered on the
 * overflowed stack, so it becomes a double fault on its IST stack
 */

/* Commits a new stack and returns its top (the initial RSP, aligned to 16). Panics if memory runs out */
uint64_t kernel_stack_allocate(void);

/* Returns a stack for reuse. It stays committed: creating a thread then costs no page table work */
void kernel_stack_free(uint64_t stack_top);

/* True if the address is inside some kernel stack slot, the guard page included */
int kernel_stack_contains(uint64_t address);
