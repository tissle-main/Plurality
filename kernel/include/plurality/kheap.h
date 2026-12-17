#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Heap of the kernel's own structures (threads, queues, tables of the scheduler). Not for managed objects: those live
 * in the spaces of HandleGC.
 *
 * Up to KHEAP_LARGEST_SMALL bytes: slab caches of power-of-two sizes from 16 bytes, one 4 KiB frame per slab, reached
 * through the direct map. Larger: whole pages in the heap region of the layout, with an unmapped guard page after
 * every allocation. Every allocation is aligned to 16 bytes. Thread-safe.
 *
 * Checks: kfree panics on a pointer the heap did not hand out and on a double free. Freed small objects are filled
 * with KHEAP_POISON (except the first 8 bytes, the free list link), so a use after free reads garbage that stands out
 */

#define KHEAP_LARGEST_SMALL 1024
#define KHEAP_POISON 0xDE

/* NULL for size 0 or when memory runs out */
void *kmalloc(size_t size);

/* kmalloc, zeroed */
void *kzalloc(size_t size);

/* Ignores NULL */
void kfree(void *pointer);

/* Size the allocation actually has: the size class, or the large allocation rounded to whole pages minus its header */
size_t kmalloc_usable_size(const void *pointer);
