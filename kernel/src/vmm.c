#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/smp.h>
#include <plurality/spinlock.h>
#include <plurality/string.h>
#include <plurality/vmm.h>
#include <plurality/x86_64/cpu.h>

/* Bits of a page table entry */
#define PTE_PRESENT ((uint64_t)1 << 0)
#define PTE_WRITE ((uint64_t)1 << 1)
#define PTE_WRITE_THROUGH ((uint64_t)1 << 3)
#define PTE_CACHE_DISABLE ((uint64_t)1 << 4)
#define PTE_LARGE ((uint64_t)1 << 7)            /* in a page directory entry: maps 2 MiB */
#define PTE_PAT_SMALL ((uint64_t)1 << 7)        /* in a page table entry: the PAT bit */
#define PTE_GLOBAL ((uint64_t)1 << 8)
#define PTE_PAT_LARGE ((uint64_t)1 << 12)       /* in a 2 MiB entry: the PAT bit */
#define PTE_NO_EXECUTE ((uint64_t)1 << 63)
#define PTE_ADDRESS ((uint64_t)0x000FFFFFFFFFF000)
#define PTE_LARGE_ADDRESS ((uint64_t)0x000FFFFFFFE00000)

/* Levels of the walk: 3 = PML4, 2 = page directory pointer table, 1 = page directory, 0 = page table */
enum
{
    LEVEL_PML4 = 3,
    LEVEL_DIRECTORY = 1,
    LEVEL_TABLE = 0,
    ENTRIES_PER_TABLE = 512,
};

enum map_result
{
    MAP_OK,
    MAP_NO_MEMORY,
};

/* Bounds of the kernel sections, from the linker script */
extern const uint8_t kernel_start[], kernel_text_start[], kernel_text_end[];
extern const uint8_t kernel_rodata_start[], kernel_rodata_end[], kernel_data_start[], kernel_end[];

static struct spinlock lock = SPINLOCK_INIT;
static uint64_t root_physical;

static unsigned table_index(uint64_t virtual_address, int level)
{
    return (virtual_address >> (12 + 9 * level)) & (ENTRIES_PER_TABLE - 1);
}

static uint64_t *table_at(uint64_t physical)
{
    return phys_to_virt(physical);
}

/* A zeroed frame for a page table, or 0 */
static uint64_t new_table(void)
{
    uint64_t physical = pmm_alloc_page();
    if(physical != 0)
    {
        memset(table_at(physical), 0, PAGE_SIZE);
    }
    return physical;
}

/*
 * PAT entries as Limine sets them: 0 = write-back, 3 = uncached, 5 = write-combining. The index is PAT:PCD:PWT
 */
static uint64_t entry_bits(unsigned flags, bool large)
{
    uint64_t bits = PTE_PRESENT;
    if((flags & VMM_WRITE) != 0)
    {
        bits |= PTE_WRITE;
    }
    if((flags & VMM_EXECUTE) == 0)
    {
        bits |= PTE_NO_EXECUTE;
    }
    if((flags & VMM_GLOBAL) != 0)
    {
        bits |= PTE_GLOBAL;
    }
    if((flags & VMM_UNCACHED) != 0)
    {
        bits |= PTE_CACHE_DISABLE | PTE_WRITE_THROUGH;
    }
    else if((flags & VMM_WRITE_COMBINING) != 0)
    {
        bits |= PTE_WRITE_THROUGH | (large ? PTE_PAT_LARGE : PTE_PAT_SMALL);
    }
    if(large)
    {
        bits |= PTE_LARGE;
    }
    return bits;
}

static unsigned entry_flags(uint64_t entry, bool large)
{
    unsigned flags = 0;
    if((entry & PTE_WRITE) != 0)
    {
        flags |= VMM_WRITE;
    }
    if((entry & PTE_NO_EXECUTE) == 0)
    {
        flags |= VMM_EXECUTE;
    }
    if((entry & PTE_GLOBAL) != 0)
    {
        flags |= VMM_GLOBAL;
    }
    bool pat = (entry & (large ? PTE_PAT_LARGE : PTE_PAT_SMALL)) != 0;
    bool cache_disable = (entry & PTE_CACHE_DISABLE) != 0;
    bool write_through = (entry & PTE_WRITE_THROUGH) != 0;
    if(!pat && cache_disable && write_through)
    {
        flags |= VMM_UNCACHED;
    }
    else if(pat && !cache_disable && write_through)
    {
        flags |= VMM_WRITE_COMBINING;
    }
    return flags;
}

/*
 * The present leaf entry that maps the address: *level is LEVEL_TABLE for 4 KiB, LEVEL_DIRECTORY for 2 MiB.
 * NULL if nothing maps it
 */
static uint64_t *find_leaf(uint64_t root, uint64_t virtual_address, int *level)
{
    uint64_t *table = table_at(root);
    for(int current = LEVEL_PML4; current >= LEVEL_TABLE; current--)
    {
        uint64_t *entry = &table[table_index(virtual_address, current)];
        if((*entry & PTE_PRESENT) == 0)
        {
            return NULL;
        }
        if(current == LEVEL_TABLE || (current == LEVEL_DIRECTORY && (*entry & PTE_LARGE) != 0))
        {
            *level = current;
            return entry;
        }
        if((*entry & PTE_LARGE) != 0)
        {
            panic("vmm: 1 GiB page at %016lx: the kernel never maps them", virtual_address);
        }
        table = table_at(*entry & PTE_ADDRESS);
    }
    return NULL;
}

/*
 * Maps one page of the given level (LEVEL_TABLE or LEVEL_DIRECTORY), creating the tables on the way.
 * Intermediate entries are writable and executable: the leaf decides. Panics on a conflicting mapping
 */
static enum map_result map_one(uint64_t root, uint64_t virtual_address, uint64_t physical, unsigned flags, int level)
{
    uint64_t *table = table_at(root);
    for(int current = LEVEL_PML4; current > level; current--)
    {
        uint64_t *entry = &table[table_index(virtual_address, current)];
        if((*entry & PTE_PRESENT) == 0)
        {
            uint64_t created = new_table();
            if(created == 0)
            {
                return MAP_NO_MEMORY;
            }
            *entry = created | PTE_PRESENT | PTE_WRITE;
        }
        else if((*entry & PTE_LARGE) != 0)
        {
            panic("vmm: %016lx is already covered by a large page", virtual_address);
        }
        table = table_at(*entry & PTE_ADDRESS);
    }
    uint64_t *entry = &table[table_index(virtual_address, level)];
    if((*entry & PTE_PRESENT) != 0)
    {
        panic("vmm: %016lx is already mapped (entry %016lx)", virtual_address, *entry);
    }
    *entry = physical | entry_bits(flags, level == LEVEL_DIRECTORY);
    invlpg(virtual_address);
    return MAP_OK;
}

static void check_alignment(uint64_t virtual_address, uint64_t physical, uint64_t size)
{
    if(virtual_address % size != 0 || physical % size != 0)
    {
        panic("vmm: misaligned mapping %016lx -> %016lx", virtual_address, physical);
    }
}

void vmm_map_page(uint64_t virtual_address, uint64_t physical, unsigned flags)
{
    check_alignment(virtual_address, physical, PAGE_SIZE);
    spinlock_lock(&lock);
    enum map_result result = map_one(root_physical, virtual_address, physical, flags, LEVEL_TABLE);
    spinlock_unlock(&lock);
    if(result == MAP_NO_MEMORY)
    {
        panic("vmm: no memory for page tables");
    }
}

void vmm_map_large_page(uint64_t virtual_address, uint64_t physical, unsigned flags)
{
    check_alignment(virtual_address, physical, LARGE_PAGE_SIZE);
    spinlock_lock(&lock);
    enum map_result result = map_one(root_physical, virtual_address, physical, flags, LEVEL_DIRECTORY);
    spinlock_unlock(&lock);
    if(result == MAP_NO_MEMORY)
    {
        panic("vmm: no memory for page tables");
    }
}

static void invalidate_page(void *address)
{
    invlpg((uint64_t)address);
}

struct flush_range
{
    uint64_t start;
    uint64_t end;
};

/* Above this many pages a CPU reloads CR3 instead (the kernel maps nothing global) */
enum { FLUSH_PAGE_LIMIT = 64 };

static void invalidate_range(void *argument)
{
    const struct flush_range *range = argument;
    if((range->end - range->start) / PAGE_SIZE > FLUSH_PAGE_LIMIT)
    {
        write_cr3(read_cr3());
        return;
    }
    for(uint64_t address = range->start; address < range->end; address += PAGE_SIZE)
    {
        invlpg(address);
    }
}

/* Clears the leaf of the expected level and returns its frame; 0 if nothing is mapped. No shootdown */
static uint64_t clear_leaf(uint64_t virtual_address, int expected_level)
{
    spinlock_lock(&lock);
    int level;
    uint64_t *entry = find_leaf(root_physical, virtual_address, &level);
    uint64_t physical = 0;
    if(entry != NULL)
    {
        if(level != expected_level)
        {
            spinlock_unlock(&lock);
            panic("vmm: unmap of %016lx with the wrong page size", virtual_address);
        }
        physical = *entry & (level == LEVEL_DIRECTORY ? PTE_LARGE_ADDRESS : PTE_ADDRESS);
        *entry = 0;
        invlpg(virtual_address);
    }
    spinlock_unlock(&lock);
    return physical;
}

/* Clears the leaf of the expected level and returns its frame; 0 if nothing is mapped */
static uint64_t unmap_one(uint64_t virtual_address, int expected_level)
{
    spinlock_lock(&lock);
    int level;
    uint64_t *entry = find_leaf(root_physical, virtual_address, &level);
    uint64_t physical = 0;
    if(entry != NULL)
    {
        if(level != expected_level)
        {
            spinlock_unlock(&lock);
            panic("vmm: unmap of %016lx with the wrong page size", virtual_address);
        }
        physical = *entry & (level == LEVEL_DIRECTORY ? PTE_LARGE_ADDRESS : PTE_ADDRESS);
        *entry = 0;
        invlpg(virtual_address);
    }
    spinlock_unlock(&lock);
    if(physical != 0)
    {
        /*
         * TLB shootdown: the frame is reused only after no CPU can still reach it through a stale entry. One
         * invlpg also drops a 2 MiB entry. One call per page for now; batching comes when decommit gets hot
         */
        smp_call_others(invalidate_page, (void *)virtual_address);
    }
    return physical;
}

uint64_t vmm_unmap_page(uint64_t virtual_address)
{
    return unmap_one(virtual_address, LEVEL_TABLE);
}

uint64_t vmm_unmap_large_page(uint64_t virtual_address)
{
    return unmap_one(virtual_address, LEVEL_DIRECTORY);
}

bool vmm_translate(uint64_t virtual_address, uint64_t *physical, unsigned *flags, bool *large)
{
    spinlock_lock(&lock);
    int level;
    uint64_t *entry = find_leaf(root_physical, virtual_address, &level);
    bool mapped = entry != NULL;
    if(mapped)
    {
        bool is_large = level == LEVEL_DIRECTORY;
        uint64_t size = is_large ? LARGE_PAGE_SIZE : PAGE_SIZE;
        *physical = (*entry & (is_large ? PTE_LARGE_ADDRESS : PTE_ADDRESS)) + virtual_address % size;
        *flags = entry_flags(*entry, is_large);
        *large = is_large;
    }
    spinlock_unlock(&lock);
    return mapped;
}

static bool commit(uint64_t virtual_address, uint64_t size, unsigned flags, bool large)
{
    uint64_t page_size = large ? LARGE_PAGE_SIZE : PAGE_SIZE;
    if(virtual_address % page_size != 0 || size % page_size != 0)
    {
        panic("vmm: misaligned commit %016lx + %lx", virtual_address, size);
    }
    for(uint64_t offset = 0; offset < size; offset += page_size)
    {
        uint64_t physical = large ? pmm_alloc_large_page() : pmm_alloc_page();
        enum map_result result = MAP_NO_MEMORY;
        if(physical != 0)
        {
            memset(phys_to_virt(physical), 0, page_size);
            spinlock_lock(&lock);
            result = map_one(root_physical, virtual_address + offset, physical, flags,
                large ? LEVEL_DIRECTORY : LEVEL_TABLE);
            spinlock_unlock(&lock);
        }
        if(result != MAP_OK)
        {
            if(physical != 0)
            {
                large ? pmm_free_large_page(physical) : pmm_free_page(physical);
            }
            vmm_decommit(virtual_address, offset);
            return false;
        }
    }
    return true;
}

bool vmm_commit_missing(uint64_t virtual_address, uint64_t size, unsigned flags)
{
    if(virtual_address % PAGE_SIZE != 0 || size % PAGE_SIZE != 0)
    {
        panic("vmm: misaligned commit %016lx + %lx", virtual_address, size);
    }
    for(uint64_t address = virtual_address; address < virtual_address + size; address += PAGE_SIZE)
    {
        int level;
        spinlock_lock(&lock);
        bool mapped = find_leaf(root_physical, address, &level) != NULL;
        spinlock_unlock(&lock);
        if(mapped)
        {
            continue;
        }
        uint64_t physical = pmm_alloc_page();
        if(physical == 0)
        {
            return false;
        }
        memset(phys_to_virt(physical), 0, PAGE_SIZE);
        spinlock_lock(&lock);
        enum map_result result = map_one(root_physical, address, physical, flags, LEVEL_TABLE);
        spinlock_unlock(&lock);
        if(result != MAP_OK)
        {
            pmm_free_page(physical);
            return false;
        }
    }
    return true;
}

bool vmm_commit(uint64_t virtual_address, uint64_t size, unsigned flags)
{
    return commit(virtual_address, size, flags, false);
}

bool vmm_commit_large(uint64_t virtual_address, uint64_t size, unsigned flags)
{
    return commit(virtual_address, size, flags, true);
}

/*
 * Frames of unmapped pages wait in a batch until one shootdown covers them all: a decommit of a region of HandleGC
 * would otherwise send an IPI per page
 */
enum { DECOMMIT_BATCH = 64 };

struct decommit_batch
{
    struct flush_range range;
    uint32_t count;
    uint64_t frames[DECOMMIT_BATCH];
    bool large[DECOMMIT_BATCH];
};

static void flush_batch(struct decommit_batch *batch)
{
    if(batch->count == 0)
    {
        return;
    }
    smp_call_others(invalidate_range, &batch->range);
    for(uint32_t index = 0; index < batch->count; index++)
    {
        batch->large[index] ? pmm_free_large_page(batch->frames[index]) : pmm_free_page(batch->frames[index]);
    }
    batch->count = 0;
}

void vmm_decommit(uint64_t virtual_address, uint64_t size)
{
    uint64_t end = virtual_address + size;
    uint64_t address = virtual_address;
    struct decommit_batch batch;
    batch.count = 0;
    while(address < end)
    {
        spinlock_lock(&lock);
        int level;
        uint64_t *entry = find_leaf(root_physical, address, &level);
        spinlock_unlock(&lock);
        if(entry == NULL)
        {
            address += PAGE_SIZE;
            continue;
        }
        bool large = level == LEVEL_DIRECTORY;
        if(large && (address % LARGE_PAGE_SIZE != 0 || address + LARGE_PAGE_SIZE > end))
        {
            panic("vmm: decommit of a part of the 2 MiB page at %016lx", align_down(address, LARGE_PAGE_SIZE));
        }
        uint64_t page_size = large ? LARGE_PAGE_SIZE : PAGE_SIZE;
        if(batch.count == 0)
        {
            batch.range.start = address;
        }
        batch.frames[batch.count] = clear_leaf(address, level);
        batch.large[batch.count] = large;
        batch.count++;
        address += page_size;
        batch.range.end = address;
        if(batch.count == DECOMMIT_BATCH)
        {
            flush_batch(&batch);
        }
    }
    flush_batch(&batch);
}

static uint64_t mmio_next = KERNEL_MMIO_BASE;

void *vmm_map_mmio(uint64_t physical, uint64_t size)
{
    uint64_t first = align_down(physical, PAGE_SIZE);
    uint64_t length = align_up(physical + size, PAGE_SIZE) - first;
    spinlock_lock(&lock);
    uint64_t base = mmio_next;
    if(base + length > KERNEL_MMIO_BASE + KERNEL_MMIO_SIZE)
    {
        spinlock_unlock(&lock);
        panic("vmm: the MMIO region is full");
    }
    mmio_next += length;
    for(uint64_t offset = 0; offset < length; offset += PAGE_SIZE)
    {
        if(map_one(root_physical, base + offset, first + offset, VMM_WRITE | VMM_UNCACHED, LEVEL_TABLE) != MAP_OK)
        {
            spinlock_unlock(&lock);
            panic("vmm: no memory for page tables");
        }
    }
    spinlock_unlock(&lock);
    return (void *)(base + physical - first);
}

uint64_t vmm_root(void)
{
    return root_physical;
}

/* Maps [start, end) of the kernel image to its frames, 4 KiB pages */
static void map_kernel_range(const uint8_t *start, const uint8_t *end, unsigned flags,
    const struct limine_executable_address_response *executable)
{
    for(uint64_t address = (uint64_t)start; address < align_up((uint64_t)end, PAGE_SIZE); address += PAGE_SIZE)
    {
        uint64_t physical = address - executable->virtual_base + executable->physical_base;
        if(map_one(root_physical, address, physical, flags, LEVEL_TABLE) != MAP_OK)
        {
            panic("vmm: no memory for the kernel page tables");
        }
    }
}

/* Memory types Limine maps in its direct map (base revision 4 and later); the kernel's direct map keeps them */
static bool direct_mapped(uint64_t type)
{
    switch(type)
    {
        case LIMINE_MEMMAP_USABLE:
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
        case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
        case LIMINE_MEMMAP_FRAMEBUFFER:
        case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
        case LIMINE_MEMMAP_ACPI_NVS:
        case LIMINE_MEMMAP_RESERVED_MAPPED:
            return true;
        default:
            return false;
    }
}

/*
 * Direct map of one memory map entry: 2 MiB pages where the frame is aligned and whole, 4 KiB pages at the edges.
 * Two entries may share a 4 KiB page at an unaligned boundary: a page already mapped is left as is
 */
static void map_direct(uint64_t base, uint64_t length, unsigned flags)
{
    uint64_t end = align_up(base + length, PAGE_SIZE);
    uint64_t physical = align_down(base, PAGE_SIZE);
    while(physical < end)
    {
        uint64_t virtual_address = physical + hhdm_offset;
        enum map_result result = MAP_OK;
        if(physical % LARGE_PAGE_SIZE == 0 && physical + LARGE_PAGE_SIZE <= end)
        {
            result = map_one(root_physical, virtual_address, physical, flags, LEVEL_DIRECTORY);
            physical += LARGE_PAGE_SIZE;
        }
        else
        {
            int level;
            if(find_leaf(root_physical, virtual_address, &level) == NULL)
            {
                result = map_one(root_physical, virtual_address, physical, flags, LEVEL_TABLE);
            }
            physical += PAGE_SIZE;
        }
        if(result != MAP_OK)
        {
            panic("vmm: no memory for the direct map");
        }
    }
}

void vmm_init(const struct limine_memmap_response *memmap, const struct limine_executable_address_response *executable)
{
    if((read_msr(MSR_EFER) & EFER_NXE) == 0)
    {
        panic("vmm: no-execute is off (EFER.NXE): Limine enables it, so the CPU lacks it");
    }

    /* Built while Limine's tables are active: the new tables are reached through its direct map */
    root_physical = new_table();
    if(root_physical == 0)
    {
        panic("vmm: no memory for the page tables");
    }

    /* The request section before the text holds data that Limine filled */
    map_kernel_range(kernel_start, kernel_text_start, VMM_WRITE, executable);
    map_kernel_range(kernel_text_start, kernel_text_end, VMM_EXECUTE, executable);
    map_kernel_range(kernel_rodata_start, kernel_rodata_end, 0, executable);
    map_kernel_range(kernel_data_start, kernel_end, VMM_WRITE, executable);

    for(uint64_t index = 0; index < memmap->entry_count; index++)
    {
        const struct limine_memmap_entry *entry = memmap->entries[index];
        if(direct_mapped(entry->type))
        {
            map_direct(entry->base, entry->length,
                VMM_WRITE | (entry->type == LIMINE_MEMMAP_FRAMEBUFFER ? VMM_WRITE_COMBINING : 0));
        }
    }

    write_cr3(root_physical);
}
