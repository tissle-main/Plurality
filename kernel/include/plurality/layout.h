#pragma once

#include <stdint.h>

/*
 * Virtual address space of Plurality. One address space for the kernel and every process: the processes are isolated
 * by the language, not by page tables.
 *
 * Lower half, 0x0000_0000_0000_0000 .. 0x0000_8000_0000_0000 (128 TiB): the shared space of HandleGC. The handle word
 * keeps 47 address bits, so every managed object lives here.
 *   0 .. 2 MiB                          never mapped: a null pointer (or a small offset from one) faults
 *   HANDLEGC_LOWER_BASE, 64 TiB         lower space of HandleGC: the global heap (up from the base) and the allocation
 *                                       heap (down from the end), as LowerAddressSpace in the prototype
 *   HANDLEGC_UPPER_BASE, 16 TiB         upper space of HandleGC: Globals, hardware threads, chunk bitmap, handle table
 *                                       (the handle table on 2 MiB pages: TLB misses on handle reads were the largest
 *                                       cost of the prototype)
 *
 * Higher half:
 *   0xffff_8000_0000_0000                direct map of physical memory (HHDM), at the offset Limine chose
 *   KERNEL_STACKS_BASE                   kernel stacks, each with an unmapped guard page below it
 *   KERNEL_HEAP_BASE                     large allocations of the kernel heap, each with a guard page after it
 *   KERNEL_MMIO_BASE                     registers of devices (local APIC, later HPET, PCI BARs), uncached
 *   0xffff_ffff_8000_0000                kernel image (the top 2 GiB: -mcmodel=kernel)
 *
 * Only the layout is fixed here; reservation is the layout itself, and memory is committed on demand (vmm_commit).
 */

#define NULL_GUARD_END ((uint64_t)2 * 1024 * 1024)

#define HANDLEGC_LOWER_BASE ((uint64_t)0x0000010000000000)     /* 1 TiB */
#define HANDLEGC_LOWER_SIZE ((uint64_t)64 << 40)
#define HANDLEGC_UPPER_BASE ((uint64_t)0x0000700000000000)     /* 112 TiB */
#define HANDLEGC_UPPER_SIZE ((uint64_t)16 << 40)

#define KERNEL_STACKS_BASE ((uint64_t)0xffffff0000000000)
#define KERNEL_STACKS_SIZE ((uint64_t)512 << 30)
#define KERNEL_STACK_SIZE ((uint64_t)64 * 1024)

/* Distance between kernel stacks: the stack and one unmapped guard page */
#define KERNEL_STACK_SLOT (KERNEL_STACK_SIZE + 4096)

#define KERNEL_HEAP_BASE ((uint64_t)0xffffff8000000000)
#define KERNEL_HEAP_SIZE ((uint64_t)256 << 30)

#define KERNEL_MMIO_BASE ((uint64_t)0xffffffc000000000)
#define KERNEL_MMIO_SIZE ((uint64_t)64 << 30)

#define KERNEL_IMAGE_BASE ((uint64_t)0xffffffff80000000)
