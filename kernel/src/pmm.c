#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/spinlock.h>

enum
{
    BITS_PER_WORD = 64,
    WORDS_PER_LARGE_PAGE = PAGES_PER_LARGE_PAGE / BITS_PER_WORD,
    MAX_REGIONS = 128,
};

_Static_assert(PAGES_PER_LARGE_PAGE % BITS_PER_WORD == 0, "a 2 MiB frame is whole bitmap words");

#define ALL_FREE (~0ull)

/* A usable region, page-aligned inward: [base, end) */
struct region
{
    uint64_t base;
    uint64_t end;
};

static struct spinlock lock = SPINLOCK_INIT;

/* Bit (page % 64) of word (page / 64) is 1 if the frame is free. Frames outside the usable regions are always 0 */
static uint64_t *bitmap;
static uint64_t word_count;
static uint64_t bitmap_physical;
static uint64_t bitmap_bytes;

static struct region regions[MAX_REGIONS];
static int region_count;

static uint64_t free_pages;
static uint64_t managed_pages;

/* Where the last searches stopped: the next one starts there, so it does not rescan the used start every time */
static uint64_t page_hint;
static uint64_t large_hint;

static void mark_free(uint64_t page)
{
    bitmap[page / BITS_PER_WORD] |= 1ull << (page % BITS_PER_WORD);
}

static void mark_used(uint64_t page)
{
    bitmap[page / BITS_PER_WORD] &= ~(1ull << (page % BITS_PER_WORD));
}

static bool is_free(uint64_t page)
{
    return (bitmap[page / BITS_PER_WORD] >> (page % BITS_PER_WORD)) & 1;
}

static const struct region *find_region(uint64_t physical)
{
    for(int index = 0; index < region_count; index++)
    {
        if(physical >= regions[index].base && physical < regions[index].end)
        {
            return &regions[index];
        }
    }
    return NULL;
}

/*
 * Adds a region and merges touching ones: a 2 MiB frame may span two regions that meet (usable memory next to reclaimed
 * bootloader memory), and the checks on free look for the frame inside one region
 */
static void add_region(uint64_t base, uint64_t end)
{
    if(region_count == MAX_REGIONS)
    {
        panic("pmm: more than %d regions", MAX_REGIONS);
    }
    regions[region_count++] = (struct region){ .base = base, .end = end };
    bool merged = true;
    while(merged)
    {
        merged = false;
        for(int first = 0; first < region_count && !merged; first++)
        {
            for(int second = 0; second < region_count && !merged; second++)
            {
                if(first != second && regions[first].end == regions[second].base)
                {
                    regions[first].end = regions[second].end;
                    regions[second] = regions[--region_count];
                    merged = true;
                }
            }
        }
    }
}

int pmm_owns(uint64_t physical)
{
    return find_region(physical) != NULL;
}

void pmm_init(const struct limine_memmap_response *memmap)
{
    uint64_t highest = 0;
    for(uint64_t index = 0; index < memmap->entry_count; index++)
    {
        const struct limine_memmap_entry *entry = memmap->entries[index];
        if(entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE)
        {
            /* Not managed yet, but the bitmap must cover it for pmm_reclaim */
            uint64_t end = align_down(entry->base + entry->length, PAGE_SIZE);
            if(end > highest)
            {
                highest = end;
            }
            continue;
        }
        if(entry->type != LIMINE_MEMMAP_USABLE)
        {
            continue;
        }
        uint64_t base = align_up(entry->base, PAGE_SIZE);
        uint64_t end = align_down(entry->base + entry->length, PAGE_SIZE);
        if(end <= base)
        {
            continue;
        }
        add_region(base, end);
        if(end > highest)
        {
            highest = end;
        }
    }
    if(region_count == 0)
    {
        panic("pmm: no usable memory");
    }

    /* Whole 2 MiB groups, so the search for large frames never reads past the bitmap */
    word_count = align_up(highest / PAGE_SIZE, PAGES_PER_LARGE_PAGE) / BITS_PER_WORD;
    bitmap_bytes = align_up(word_count * sizeof(uint64_t), PAGE_SIZE);
    for(int index = 0; index < region_count && bitmap == NULL; index++)
    {
        if(regions[index].end - regions[index].base >= bitmap_bytes)
        {
            bitmap_physical = regions[index].base;
            bitmap = phys_to_virt(bitmap_physical);
        }
    }
    if(bitmap == NULL)
    {
        panic("pmm: no usable region holds the bitmap of %lu bytes", bitmap_bytes);
    }

    for(uint64_t word = 0; word < word_count; word++)
    {
        bitmap[word] = 0;
    }
    for(int index = 0; index < region_count; index++)
    {
        for(uint64_t page = regions[index].base / PAGE_SIZE; page < regions[index].end / PAGE_SIZE; page++)
        {
            mark_free(page);
            managed_pages++;
        }
    }
    for(uint64_t page = bitmap_physical / PAGE_SIZE; page < (bitmap_physical + bitmap_bytes) / PAGE_SIZE; page++)
    {
        mark_used(page);
    }
    /* Address 0 means "no memory" to the callers */
    mark_used(0);

    for(uint64_t word = 0; word < word_count; word++)
    {
        free_pages += (uint64_t)__builtin_popcountll(bitmap[word]);
    }
}

uint64_t pmm_reclaim(uint64_t base, uint64_t length)
{
    uint64_t start = align_up(base, PAGE_SIZE);
    uint64_t end = align_down(base + length, PAGE_SIZE);
    if(end <= start)
    {
        return 0;
    }
    if(end / PAGE_SIZE > word_count * BITS_PER_WORD)
    {
        panic("pmm: reclaimed memory %016lx-%016lx is past the bitmap", start, end);
    }
    spinlock_lock(&lock);
    add_region(start, end);
    uint64_t added = 0;
    for(uint64_t page = start / PAGE_SIZE; page < end / PAGE_SIZE; page++)
    {
        /* Frame 0 stays used: address 0 means "no memory" */
        if(page == 0)
        {
            continue;
        }
        if(is_free(page))
        {
            spinlock_unlock(&lock);
            panic("pmm: reclaimed frame %016lx is already free", page * PAGE_SIZE);
        }
        mark_free(page);
        added++;
    }
    managed_pages += end / PAGE_SIZE - start / PAGE_SIZE;
    free_pages += added;
    spinlock_unlock(&lock);
    return added;
}

uint64_t pmm_alloc_page(void)
{
    spinlock_lock(&lock);
    uint64_t result = 0;
    for(uint64_t step = 0; step < word_count; step++)
    {
        uint64_t word = (page_hint + step) % word_count;
        if(bitmap[word] != 0)
        {
            uint64_t page = word * BITS_PER_WORD + (uint64_t)__builtin_ctzll(bitmap[word]);
            mark_used(page);
            free_pages--;
            page_hint = word;
            result = page * PAGE_SIZE;
            break;
        }
    }
    spinlock_unlock(&lock);
    return result;
}

uint64_t pmm_alloc_large_page(void)
{
    spinlock_lock(&lock);
    uint64_t result = 0;
    uint64_t group_count = word_count / WORDS_PER_LARGE_PAGE;
    for(uint64_t step = 0; step < group_count; step++)
    {
        uint64_t group = (large_hint + step) % group_count;
        uint64_t *words = &bitmap[group * WORDS_PER_LARGE_PAGE];
        bool all_free = true;
        for(int word = 0; word < WORDS_PER_LARGE_PAGE && all_free; word++)
        {
            all_free = words[word] == ALL_FREE;
        }
        if(all_free)
        {
            for(int word = 0; word < WORDS_PER_LARGE_PAGE; word++)
            {
                words[word] = 0;
            }
            free_pages -= PAGES_PER_LARGE_PAGE;
            large_hint = group;
            result = group * LARGE_PAGE_SIZE;
            break;
        }
    }
    spinlock_unlock(&lock);
    return result;
}

void pmm_free_page(uint64_t physical)
{
    if(physical % PAGE_SIZE != 0 || !pmm_owns(physical) || physical == 0)
    {
        panic("pmm: free of a frame it does not own: %016lx", physical);
    }
    uint64_t page = physical / PAGE_SIZE;
    if(page >= bitmap_physical / PAGE_SIZE && page < (bitmap_physical + bitmap_bytes) / PAGE_SIZE)
    {
        panic("pmm: free of a frame of its own bitmap: %016lx", physical);
    }
    spinlock_lock(&lock);
    if(is_free(page))
    {
        spinlock_unlock(&lock);
        panic("pmm: double free of %016lx", physical);
    }
    mark_free(page);
    free_pages++;
    spinlock_unlock(&lock);
}

void pmm_free_large_page(uint64_t physical)
{
    const struct region *region = find_region(physical);
    if(physical % LARGE_PAGE_SIZE != 0 || region == NULL || physical + LARGE_PAGE_SIZE > region->end)
    {
        panic("pmm: free of a 2 MiB frame it does not own: %016lx", physical);
    }
    /* The allocator never hands out a large frame with the bitmap or frame 0 in it */
    if(physical == 0 || (physical < bitmap_physical + bitmap_bytes && bitmap_physical < physical + LARGE_PAGE_SIZE))
    {
        panic("pmm: free of a 2 MiB frame with its own bitmap or frame 0: %016lx", physical);
    }
    uint64_t *words = &bitmap[physical / PAGE_SIZE / BITS_PER_WORD];
    spinlock_lock(&lock);
    for(int word = 0; word < WORDS_PER_LARGE_PAGE; word++)
    {
        if(words[word] != 0)
        {
            spinlock_unlock(&lock);
            panic("pmm: double free in the 2 MiB frame %016lx", physical);
        }
    }
    for(int word = 0; word < WORDS_PER_LARGE_PAGE; word++)
    {
        words[word] = ALL_FREE;
    }
    free_pages += PAGES_PER_LARGE_PAGE;
    spinlock_unlock(&lock);
}

uint64_t pmm_free_page_count(void)
{
    spinlock_lock(&lock);
    uint64_t result = free_pages;
    spinlock_unlock(&lock);
    return result;
}

uint64_t pmm_managed_page_count(void)
{
    return managed_pages;
}
