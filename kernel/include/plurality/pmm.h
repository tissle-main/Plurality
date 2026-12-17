#pragma once

#include <stdint.h>

struct limine_memmap_response;

/*
 * Physical memory manager: a bitmap with one bit per 4 KiB frame, bit 1 = frame free (the convention of HandleGC's
 * chunk bitmap). Only the memory Limine reports as usable is managed for now; bootloader-reclaimable memory joins
 * after the kernel switches to its own page tables (stage 3).
 *
 * Frames are not zeroed. Address 0 is never handed out, so it means "no memory". All functions are thread-safe
 */

/* Builds the bitmap from the memory map. The bitmap itself lives in usable memory and is marked used */
void pmm_init(const struct limine_memmap_response *memmap);

/* A free 4 KiB frame, or 0 if there is none */
uint64_t pmm_alloc_page(void);

/* A free 2 MiB frame aligned to 2 MiB (512 consecutive free 4 KiB frames), or 0 if there is none */
uint64_t pmm_alloc_large_page(void);

/* Returns a frame. Panics on an address the manager does not own, a misaligned address or a frame already free */
void pmm_free_page(uint64_t physical);
void pmm_free_large_page(uint64_t physical);

/* Counts of 4 KiB frames */
uint64_t pmm_free_page_count(void);
uint64_t pmm_managed_page_count(void);

/* True if the frame is inside a region the manager owns (usable memory, the bitmap included) */
int pmm_owns(uint64_t physical);
