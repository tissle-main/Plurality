#pragma once

#include <stdint.h>

/* Sizes of x86-64 pages */
#define PAGE_SIZE ((uint64_t)4096)
#define LARGE_PAGE_SIZE ((uint64_t)2 * 1024 * 1024)
#define PAGES_PER_LARGE_PAGE (LARGE_PAGE_SIZE / PAGE_SIZE)

/* Offset of the higher half direct map: physical address + offset = virtual address. Set once at boot */
extern uint64_t hhdm_offset;

static inline void *phys_to_virt(uint64_t physical)
{
    return (void *)(physical + hhdm_offset);
}

static inline uint64_t align_down(uint64_t value, uint64_t alignment)
{
    return value & ~(alignment - 1);
}

static inline uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}
