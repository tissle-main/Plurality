#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/kheap.h>
#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/print.h>
#include <plurality/spinlock.h>
#include <plurality/string.h>
#include <plurality/time.h>
#include <plurality/vmm.h>

/*
 * Spaces, handle table and allocation heap: LowerAddressSpace, UpperAddressSpace, HandleTable, HandleTableBitmap,
 * HandleTableChunk and AllocationHeap of the prototype. The lower space is reserved by the layout and committed as the
 * heaps grow; the upper space commits the globals and the bitmap at once, the table in 2 MiB pages as chunks are taken
 */

static uint8_t *align_page_down(uint8_t *address)
{
    return (uint8_t *)((uint64_t)address & ~(HGC_PAGE_SIZE - 1));
}

static uint8_t *align_page_up(uint8_t *address)
{
    return align_page_down(address + HGC_PAGE_SIZE - 1);
}

static uint64_t globals_size(uint32_t mutator_count)
{
    uint64_t hardware_threads = align_up(sizeof(struct hgc_globals), HGC_CACHE_LINE);
    return align_up(hardware_threads + (uint64_t)mutator_count * sizeof(struct hgc_hardware_thread), HGC_PAGE_SIZE);
}

bool hgc_spaces_init(void)
{
    const struct hgc_config *config = &hgc.config;
    hgc.lower_start = (uint8_t *)HANDLEGC_LOWER_BASE;
    hgc.lower_size = config->lower_space_size;
    hgc.uncommitted_low = hgc.lower_start;
    hgc.uncommitted_high = hgc_lower_end();

    uint8_t *upper = (uint8_t *)HANDLEGC_UPPER_BASE;
    uint64_t globals_bytes = globals_size(config->mutator_count);
    if(!vmm_commit((uint64_t)upper, globals_bytes + HGC_BITMAP_SIZE, VMM_WRITE))
    {
        return false;
    }
    hgc.globals = (struct hgc_globals *)upper;
    hgc.globals->hardware_threads = (struct hgc_hardware_thread *)(upper
        + align_up(sizeof(struct hgc_globals), HGC_CACHE_LINE));
    hgc.globals->mutator_count = config->mutator_count;
    hgc.globals->allocation_heap_lock = (struct spinlock)SPINLOCK_INIT;
    hgc.handle_bitmap = (uint64_t *)(upper + globals_bytes);
    hgc.handle_table = (uint64_t *)(upper + HGC_TABLE_OFFSET);
    hgc.table_committed = 0;
    hgc.table_lock = (struct spinlock)SPINLOCK_INIT;
    /* Every chunk is free */
    memset(hgc.handle_bitmap, 0xFF, HGC_BITMAP_SIZE);

    hgc_unmanaged_init();
    uint64_t region_count = hgc.lower_size / config->allocation_region_size + 1;
    hgc.region_freed_ns = kzalloc(region_count * sizeof(uint64_t));
    return hgc.region_freed_ns != NULL;
}

void hgc_spaces_release(void)
{
    vmm_decommit(HANDLEGC_LOWER_BASE, hgc.lower_size);
    /* Globals, bitmap and the 2 MiB pages of the table; the hole between them is skipped */
    vmm_decommit(HANDLEGC_UPPER_BASE, HGC_TABLE_OFFSET + hgc.table_committed);
    hgc_unmanaged_release();
    kfree(hgc.region_freed_ns);
    hgc.region_freed_ns = NULL;
    hgc.globals = NULL;
    hgc.handle_bitmap = NULL;
    hgc.handle_table = NULL;
    hgc.table_committed = 0;
}

/* Commit tracking of the lower space: one interval that may hold uncommitted pages. Under the heaps lock */

void hgc_mark_uncommitted(uint8_t *start, uint8_t *end)
{
    if(end <= start)
    {
        return;
    }
    if(hgc.uncommitted_low >= hgc.uncommitted_high)
    {
        hgc.uncommitted_low = start;
        hgc.uncommitted_high = end;
        return;
    }
    hgc.uncommitted_low = start < hgc.uncommitted_low ? start : hgc.uncommitted_low;
    hgc.uncommitted_high = end > hgc.uncommitted_high ? end : hgc.uncommitted_high;
}

void hgc_take_uncommitted(uint8_t *start, uint8_t *end, uint8_t **commit_start, uint8_t **commit_end)
{
    *commit_start = align_page_down(start > hgc.uncommitted_low ? start : hgc.uncommitted_low);
    *commit_end = align_page_up(end < hgc.uncommitted_high ? end : hgc.uncommitted_high);
    if(*commit_end <= *commit_start)
    {
        *commit_end = *commit_start;
        return;
    }
    if(*commit_start <= hgc.uncommitted_low)
    {
        hgc.uncommitted_low = *commit_end;
    }
    else if(*commit_end >= hgc.uncommitted_high)
    {
        hgc.uncommitted_high = *commit_start;
    }
}

bool hgc_commit(uint8_t *start, uint8_t *end)
{
    uint8_t *first = align_page_down(start);
    uint8_t *last = align_page_up(end);
    return last <= first || vmm_commit_missing((uint64_t)first, (uint64_t)(last - first), VMM_WRITE);
}

void hgc_decommit_free_space(uint8_t *start, uint8_t *end)
{
    uint8_t *first = align_page_up(start);
    uint8_t *last = align_page_down(end);
    if(last > first)
    {
        vmm_decommit((uint64_t)first, (uint64_t)(last - first));
        hgc_mark_uncommitted(first, last);
    }
}

/* Handle table */

bool hgc_table_ensure_committed(uint32_t chunk_index)
{
    uint64_t end = ((uint64_t)(chunk_index & HGC_CHUNK_INDEX_MASK) + 1) * HGC_CHUNK_HANDLES * sizeof(uint64_t);
    if(__atomic_load_n(&hgc.table_committed, __ATOMIC_ACQUIRE) >= end)
    {
        return true;
    }
    /* A short lock: the holder commits one 2 MiB page and never waits for the GC */
    spinlock_lock(&hgc.table_lock);
    bool success = true;
    uint64_t committed = hgc.table_committed;
    if(committed < end)
    {
        uint64_t target = align_up(end, HGC_TABLE_COMMIT_STEP);
        if(target > HGC_HANDLE_TABLE_SIZE)
        {
            target = HGC_HANDLE_TABLE_SIZE;
        }
        success = vmm_commit_large((uint64_t)hgc.handle_table + committed, target - committed, VMM_WRITE);
        if(success)
        {
            __atomic_store_n(&hgc.table_committed, target, __ATOMIC_RELEASE);
        }
    }
    spinlock_unlock(&hgc.table_lock);
    return success;
}

uint32_t hgc_table_committed_handles(void)
{
    return (uint32_t)(__atomic_load_n(&hgc.table_committed, __ATOMIC_ACQUIRE) / sizeof(uint64_t));
}

static uint64_t *chunk_word(uint32_t chunk_index, uint64_t *mask)
{
    chunk_index &= HGC_CHUNK_INDEX_MASK;
    *mask = (uint64_t)1 << (chunk_index % 64);
    return hgc_bitmap_word(chunk_index / 64);
}

bool hgc_chunk_mark_occupied(uint32_t chunk_index)
{
    uint64_t mask;
    uint64_t *word = chunk_word(chunk_index, &mask);
    return (__atomic_fetch_and(word, ~mask, __ATOMIC_SEQ_CST) & mask) != 0;
}

void hgc_chunk_mark_free(uint32_t chunk_index)
{
    uint64_t mask;
    uint64_t *word = chunk_word(chunk_index, &mask);
    __atomic_fetch_or(word, mask, __ATOMIC_SEQ_CST);
}

bool hgc_chunk_is_free(uint32_t chunk_index)
{
    uint64_t mask;
    uint64_t *word = chunk_word(chunk_index, &mask);
    return (__atomic_load_n(word, __ATOMIC_ACQUIRE) & mask) != 0;
}

struct hgc_chunk hgc_get_chunk(uint32_t chunk_index)
{
    uint32_t first_index = (chunk_index & HGC_CHUNK_INDEX_MASK) * HGC_CHUNK_HANDLES;
    return (struct hgc_chunk){ .first_handle = hgc_handle_at(first_index), .first_index = first_index,
        .free_bitmap = 0 };
}

bool hgc_chunk_scan(struct hgc_chunk *chunk)
{
    uint64_t bitmap = 0;
    for(uint32_t index = 0; index < HGC_CHUNK_HANDLES; index++)
    {
        if(__atomic_load_n(&chunk->first_handle[index], __ATOMIC_RELAXED) == 0)
        {
            bitmap |= (uint64_t)1 << index;
        }
    }
    chunk->free_bitmap = bitmap;
    return bitmap != 0;
}

/* Reserves a handle in the chunk for a new object; false if the chunk is full */
static bool chunk_allocate(struct hgc_chunk *chunk, void *object, uint32_t *handle_index)
{
    if(chunk->free_bitmap == 0 && !hgc_chunk_scan(chunk))
    {
        return false;
    }
    uint32_t local = (uint32_t)__builtin_ctzll(chunk->free_bitmap);
    uint32_t index = chunk->first_index + local;
    uint64_t *handle = hgc_handle_at(index);
    /* A plain write: the slot is zero and belongs to the chunk of this thread */
    __atomic_store_n(handle, (uint64_t)object & HGC_ADDRESS_MASK, __ATOMIC_RELEASE);
    chunk->free_bitmap &= ~((uint64_t)1 << local);
    *handle_index = index;
    return true;
}

bool hgc_reserve_free_chunk(struct hgc_hardware_thread *self, struct hgc_chunk *chunk)
{
    for(uint32_t word_index = 0; word_index < HGC_BITMAP_WORDS; word_index++)
    {
        uint64_t *address = hgc_bitmap_word(word_index);
        uint64_t word = __atomic_load_n(address, __ATOMIC_ACQUIRE);
        while(word != 0)
        {
            uint32_t chunk_index = word_index * 64 + (uint32_t)__builtin_ctzll(word);
            /* Publish ownership first: the GC reads the owners after the bit */
            __atomic_store_n(&self->owned_chunk, chunk_index, __ATOMIC_SEQ_CST);
            if(hgc_chunk_mark_occupied(chunk_index))
            {
                if(!hgc_table_ensure_committed(chunk_index))
                {
                    hgc_chunk_mark_free(chunk_index);
                    __atomic_store_n(&self->owned_chunk, HGC_NO_CHUNK, __ATOMIC_RELEASE);
                    return false;
                }
                *chunk = hgc_get_chunk(chunk_index);
                return true;
            }
            word = __atomic_load_n(address, __ATOMIC_ACQUIRE);
        }
    }
    __atomic_store_n(&self->owned_chunk, HGC_NO_CHUNK, __ATOMIC_RELEASE);
    return false;
}

/* HandleAllocator.Allocate: a handle in the thread's chunk, a new chunk when it is full, a GC cycle when none is free */
static bool allocate_handle(struct hgc_hardware_thread *self, void *object, uint32_t *handle_index)
{
    bool waited = false;
    uint64_t freed_mark = 0;
    for(;;)
    {
        if(self->chunk.first_handle != NULL && chunk_allocate(&self->chunk, object, handle_index))
        {
            return true;
        }
        struct hgc_chunk chunk;
        uint64_t start = time_now_ns();
        bool reserved = hgc_reserve_free_chunk(self, &chunk);
        if(reserved)
        {
            /* A free chunk has at least one free handle */
            hgc_chunk_scan(&chunk);
        }
        __atomic_add_fetch(&hgc_statistics.chunk_reservations, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&hgc_statistics.chunk_reservation_ns, time_now_ns() - start, __ATOMIC_RELAXED);
        if(reserved)
        {
            self->chunk = chunk;
            continue;
        }
        /* The full chunk is left to the GC: it must not be used again */
        self->chunk = (struct hgc_chunk){ 0 };
        if(!hgc_gc_running() || (waited && hgc_freed_chunk_count() == freed_mark))
        {
            return false;
        }
        freed_mark = hgc_freed_chunk_count();
        __atomic_add_fetch(&hgc_statistics.handle_table_waits, 1, __ATOMIC_RELAXED);
        hgc_wait_for_cycle(self);
        waited = true;
    }
}

/* Allocation heap: regions down from the end of the lower space; index 1 is the highest, the edge one the lowest */

void hgc_lock_heaps(void)
{
    spinlock_lock(&hgc.globals->allocation_heap_lock);
}

void hgc_unlock_heaps(void)
{
    spinlock_unlock(&hgc.globals->allocation_heap_lock);
}

uint64_t hgc_region_count(void)
{
    return __atomic_load_n(&hgc.globals->allocation_heap_size, __ATOMIC_ACQUIRE) / hgc.config.allocation_region_size;
}

struct hgc_region_header *hgc_region(uint64_t index)
{
    return (struct hgc_region_header *)(hgc_lower_end() - index * hgc.config.allocation_region_size);
}

uint64_t hgc_region_index(struct hgc_region_header *header)
{
    return (uint64_t)(hgc_lower_end() - (uint8_t *)header) / hgc.config.allocation_region_size;
}

/* The part of a region that may be decommitted: all after the header page */
void hgc_decommit_region_body(struct hgc_region_header *header)
{
    uint64_t size = hgc.config.allocation_region_size - HGC_PAGE_SIZE;
    if(size != 0)
    {
        vmm_decommit((uint64_t)header + HGC_PAGE_SIZE, size);
    }
}

static bool commit_region_body(struct hgc_region_header *header)
{
    uint64_t size = hgc.config.allocation_region_size - HGC_PAGE_SIZE;
    return size == 0 || vmm_commit_missing((uint64_t)header + HGC_PAGE_SIZE, size, VMM_WRITE);
}

static struct hgc_region_header *take_region_in_state(uint32_t state)
{
    for(uint64_t index = 1, count = hgc_region_count(); index <= count; index++)
    {
        /* The count may be stale if the GC returned edge regions: it claims them first and waits for safepoints */
        struct hgc_region_header *header = hgc_region(index);
        if(hgc_region_state(header) == state && hgc_claim_region(header, state))
        {
            return header;
        }
    }
    return NULL;
}

/* Grows the allocation heap by one region into the free space, keeping "reserve" free */
static struct hgc_region_header *grow(uint64_t reserve)
{
    uint64_t region_size = hgc.config.allocation_region_size;
    hgc_lock_heaps();
    uint64_t free_space = hgc_free_space();
    if(free_space < region_size || free_space - region_size < reserve)
    {
        hgc_unlock_heaps();
        return NULL;
    }
    uint64_t new_size = hgc.globals->allocation_heap_size + region_size;
    struct hgc_region_header *header = (struct hgc_region_header *)(hgc_lower_end() - new_size);
    uint8_t *commit_start;
    uint8_t *commit_end;
    hgc_take_uncommitted((uint8_t *)header, (uint8_t *)header + region_size, &commit_start, &commit_end);
    if(!hgc_commit(commit_start, commit_end))
    {
        hgc_mark_uncommitted(commit_start, commit_end);
        hgc_unlock_heaps();
        return NULL;
    }
    /* The header before the size: a searching thread must not see a zeroed header read as Free */
    header->allocated_size = HGC_REGION_HEADER_SIZE;
    hgc_set_region_state(header, HGC_REGION_ACTIVE);
    __atomic_store_n(&hgc.globals->allocation_heap_size, new_size, __ATOMIC_RELEASE);
    hgc_unlock_heaps();
    return header;
}

/* A free region, then a decommitted one, then growth: growth takes the space the GC needs for evacuation */
static struct hgc_region_header *try_take_region(uint64_t reserve, bool may_grow)
{
    struct hgc_region_header *header = take_region_in_state(HGC_REGION_FREE);
    if(header != NULL)
    {
        return header;
    }
    header = take_region_in_state(HGC_REGION_DECOMMITTED);
    if(header != NULL)
    {
        if(!commit_region_body(header))
        {
            hgc_set_region_state(header, HGC_REGION_DECOMMITTED);
            return NULL;
        }
        return header;
    }
    return may_grow ? grow(reserve) : NULL;
}

int64_t hgc_retired_limit(void)
{
    const struct hgc_config *config = &hgc.config;
    int64_t regions = (int64_t)config->retired_backlog_regions_per_mutator * config->mutator_count;
    if(config->retired_backlog_live_percent > 0)
    {
        uint64_t size = __atomic_load_n(&hgc.globals->global_heap_size, __ATOMIC_ACQUIRE);
        uint64_t dead = hgc_global_heap_dead_bytes();
        uint64_t alive = size > dead ? size - dead : 0;
        int64_t by_alive = (int64_t)(alive / 100 * config->retired_backlog_live_percent / config->allocation_region_size);
        if(by_alive > regions)
        {
            regions = by_alive;
        }
    }
    return regions;
}

struct hgc_region_header *hgc_take_free_region(struct hgc_hardware_thread *self)
{
    const struct hgc_config *config = &hgc.config;
    uint64_t threshold = (uint64_t)config->backpressure_regions_per_mutator * config->mutator_count
        * config->allocation_region_size;
    bool can_wait = self != NULL;
    bool waited = false;
    bool backlog_waited = false;
    uint64_t reclaim_mark = 0;
    for(;;)
    {
        /* Before waiting: the backpressure threshold stays free. After a cycle: one region, the evacuation reserve */
        bool gc_running = hgc_gc_running();
        uint64_t reserve = !can_wait || !gc_running ? 0 : waited ? config->allocation_region_size : threshold;
        int64_t retired_limit = 0;
        bool behind = false;
        if(can_wait && !backlog_waited && gc_running && config->retired_backlog_regions_per_mutator != 0)
        {
            int64_t retired = __atomic_load_n(&hgc.globals->retired_region_count, __ATOMIC_ACQUIRE);
            if(retired >= (int64_t)config->retired_backlog_regions_per_mutator * config->mutator_count)
            {
                retired_limit = hgc_retired_limit();
                behind = retired >= retired_limit;
            }
        }
        struct hgc_region_header *region = try_take_region(reserve, !behind);
        if(region != NULL)
        {
            return region;
        }
        if(behind)
        {
            hgc_wait_for_retired_regions(self, retired_limit);
            backlog_waited = true;
            continue;
        }
        if(!can_wait || !gc_running || (waited && hgc_reclaim_count() == reclaim_mark))
        {
            return NULL;
        }
        reclaim_mark = hgc_reclaim_count();
        hgc_wait_for_cycle(self);
        waited = true;
    }
}

bool hgc_return_edge_regions(void)
{
    bool returned = false;
    uint64_t region_size = hgc.config.allocation_region_size;
    hgc_lock_heaps();
    for(;;)
    {
        uint64_t heap_size = hgc.globals->allocation_heap_size;
        if(heap_size == 0)
        {
            break;
        }
        /* Claimed, so a searching mutator cannot take it; outside of the heap it stays Active */
        struct hgc_region_header *edge = (struct hgc_region_header *)(hgc_lower_end() - heap_size);
        uint32_t state = hgc_region_state(edge);
        if((state != HGC_REGION_FREE && state != HGC_REGION_DECOMMITTED) || !hgc_claim_region(edge, state))
        {
            break;
        }
        if(state == HGC_REGION_DECOMMITTED)
        {
            hgc_mark_uncommitted((uint8_t *)edge, (uint8_t *)edge + region_size);
        }
        __atomic_store_n(&hgc.globals->allocation_heap_size, heap_size - region_size, __ATOMIC_RELEASE);
        returned = true;
    }
    hgc_unlock_heaps();
    return returned;
}

/*
 * A large object in the unmanaged heap (unmanaged.c). Physical memory that runs out is backpressure, as for the
 * regions: the mutator waits for a GC cycle, which frees the deleted large objects and decommits the free blocks, and
 * keeps waiting while cycles free some. The block is fresh and committed, so the header is written before the handle publishes it
 */
static uint64_t *new_large(struct hgc_hardware_thread *self, uint64_t object_size, enum hgc_status *status)
{
    if(object_size > UINT32_MAX)
    {
        *status = HGC_TOO_LARGE;
        return NULL;
    }
    bool waited = false;
    uint64_t freed_mark = 0;
    struct hgc_object_header *header;
    for(;;)
    {
        header = hgc_unmanaged_allocate(object_size);
        if(header != NULL)
        {
            break;
        }
        uint64_t freed = __atomic_load_n(&hgc_statistics.large_frees, __ATOMIC_ACQUIRE);
        if(!hgc_gc_running() || (waited && freed == freed_mark))
        {
            *status = HGC_OUT_OF_MEMORY;
            return NULL;
        }
        /* Free blocks kept committed for reuse go back to the system in the cycle waited for */
        hgc_unmanaged_request_trim();
        freed_mark = freed;
        hgc_wait_for_cycle(self);
        waited = true;
    }
    header->raw = HGC_OBJECT_ALIVE;
    header->length = (uint32_t)object_size;
    uint32_t handle_index;
    if(!allocate_handle(self, header, &handle_index))
    {
        hgc_unmanaged_free(header);
        *status = HGC_OUT_OF_MEMORY;
        return NULL;
    }
    header->handle_index = handle_index;
    __atomic_add_fetch(&hgc_statistics.large_allocations, 1, __ATOMIC_RELAXED);
    *status = HGC_OK;
    return hgc_handle_at(handle_index);
}

/* ObjectAllocator.Allocate */
uint64_t *hgc_new(struct hgc_hardware_thread *self, uint32_t size, enum hgc_status *status)
{
    uint64_t region_size = hgc.config.allocation_region_size;
    uint64_t object_size = align_up((uint64_t)HGC_OBJECT_HEADER_SIZE + size, 8);
    if(object_size > hgc.config.large_object_threshold || object_size > region_size - HGC_REGION_HEADER_SIZE)
    {
        return new_large(self, object_size, status);
    }
    for(;;)
    {
        struct hgc_region_header *region = self->region;
        if(region == NULL)
        {
            uint64_t start = time_now_ns();
            region = hgc_take_free_region(self);
            __atomic_add_fetch(&hgc_statistics.region_takes, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&hgc_statistics.region_take_ns, time_now_ns() - start, __ATOMIC_RELAXED);
            if(region == NULL)
            {
                *status = HGC_OUT_OF_MEMORY;
                return NULL;
            }
            self->region = region;
        }
        uint32_t allocated = region->allocated_size;
        if(region_size - allocated >= object_size)
        {
            struct hgc_object_header *header = (struct hgc_object_header *)((uint8_t *)region + allocated);
            /* A region reused after evacuation holds old bytes: the data is zeroed */
            memset(header, 0, object_size);
            header->raw = HGC_OBJECT_ALIVE;
            header->length = (uint32_t)object_size;
            uint32_t handle_index;
            if(!allocate_handle(self, header, &handle_index))
            {
                *status = HGC_OUT_OF_MEMORY;
                return NULL;
            }
            header->handle_index = handle_index;
            region->allocated_size = allocated + (uint32_t)object_size;
            *status = HGC_OK;
            return hgc_handle_at(handle_index);
        }
        /* Retire the full region first: the GC can collect it while this thread waits. Release: the GC reads the state
         * first, then the objects */
        hgc_set_region_state(region, HGC_REGION_RETIRED);
        __atomic_add_fetch(&hgc.globals->retired_region_count, 1, __ATOMIC_RELEASE);
        self->region = NULL;
    }
}
