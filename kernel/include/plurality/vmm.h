#pragma once

#include <stdbool.h>
#include <stdint.h>

struct limine_memmap_response;
struct limine_executable_address_response;

/*
 * Virtual memory: the page tables of the single address space. Pages of 4 KiB and 2 MiB.
 * All functions are thread-safe. An unmap drops the TLB entries on every CPU (shootdown) before the frames are freed
 */

/* Mapping flags. Without VMM_EXECUTE a page is not executable (NX); everything is kernel mode */
enum
{
    VMM_WRITE = 1 << 0,
    VMM_EXECUTE = 1 << 1,
    VMM_GLOBAL = 1 << 2,
    VMM_UNCACHED = 1 << 3,
    VMM_WRITE_COMBINING = 1 << 4,
};

/*
 * Builds the kernel's own page tables and switches to them: the kernel image with per-section permissions
 * (text RX, rodata R, data RW), the direct map of physical memory at the same offset as Limine's, and nothing else.
 * The current stack, in bootloader memory, stays reachable through the direct map
 */
void vmm_init(const struct limine_memmap_response *memmap, const struct limine_executable_address_response *executable);

/* Maps one page. Panics if the page is already mapped or a 2 MiB page covers it */
void vmm_map_page(uint64_t virtual_address, uint64_t physical, unsigned flags);
void vmm_map_large_page(uint64_t virtual_address, uint64_t physical, unsigned flags);

/* Unmaps one page and returns its frame, or 0 if nothing was mapped there. The page tables themselves stay */
uint64_t vmm_unmap_page(uint64_t virtual_address);
uint64_t vmm_unmap_large_page(uint64_t virtual_address);

/* The frame and flags behind an address, the offset inside the page included; false if it is not mapped */
bool vmm_translate(uint64_t virtual_address, uint64_t *physical, unsigned *flags, bool *large);

/*
 * Maps fresh zeroed frames over [virtual_address, virtual_address + size): 4 KiB pages, or 2 MiB pages for the large
 * variant (address and size aligned to 2 MiB). Returns false and maps nothing if physical memory runs out
 */
bool vmm_commit(uint64_t virtual_address, uint64_t size, unsigned flags);
bool vmm_commit_large(uint64_t virtual_address, uint64_t size, unsigned flags);

/*
 * vmm_commit for 4 KiB pages that skips the pages already mapped (HandleGC commits ranges that may be partly committed).
 * On failure the pages mapped so far stay mapped
 */
bool vmm_commit_missing(uint64_t virtual_address, uint64_t size, unsigned flags);

/* Unmaps [virtual_address, virtual_address + size) and frees the frames, of either page size. Unmapped holes are skipped */
void vmm_decommit(uint64_t virtual_address, uint64_t size);

/*
 * Maps device registers [physical, physical + size) uncached into the MMIO region and returns the virtual address of
 * "physical" (the offset inside the page is kept). Never unmapped
 */
void *vmm_map_mmio(uint64_t physical, uint64_t size);

/* Physical address of the kernel's top-level page table */
uint64_t vmm_root(void);
