#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/kheap.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/sched.h>
#include <plurality/selftest.h>
#include <plurality/smp.h>
#include <plurality/string.h>
#include <plurality/time.h>
#include <plurality/vmm.h>

/*
 * Self-tests of HandleGC: the tests of the prototype (tests/HandleGC.Tests) that check the parts one by one, run on
 * the boot thread as the GC, then mutators on every CPU against the GC thread, with the invariants checked after
 */

static void check(bool condition, const char *what)
{
    if(!condition)
    {
        panic("self-test failed: handlegc: %s", what);
    }
}

static struct hgc_config small_config(void)
{
    struct hgc_config config = hgc_config_default();
    config.lower_space_size = (uint64_t)16 << 20;
    config.allocation_region_size = (uint64_t)64 << 10;
    config.decommit_delay_ms = UINT32_MAX;
    return config;
}

static struct hgc_object_header *header_of(uint64_t *handle)
{
    return (struct hgc_object_header *)(__atomic_load_n(handle, __ATOMIC_ACQUIRE) & HGC_ADDRESS_MASK);
}

static bool in_global_heap(const void *address)
{
    return (const uint8_t *)address >= hgc.lower_start && (const uint8_t *)address < hgc_global_heap_top();
}

static bool mapped(const void *address)
{
    uint64_t physical;
    unsigned flags;
    bool large;
    return vmm_translate((uint64_t)address, &physical, &flags, &large);
}

/* Invariants of the prototype for a quiescent heap: no mutator and no GC runs */

struct walk_totals
{
    uint64_t alive;
    uint64_t dead_bytes;
};

static void check_objects(uint8_t *start, uint8_t *end, struct walk_totals *totals, bool count_dead)
{
    while(start < end)
    {
        struct hgc_object_header *header = (struct hgc_object_header *)start;
        check(header->length >= HGC_OBJECT_HEADER_SIZE && header->length % 8 == 0
            && header->length <= (uint64_t)(end - start), "object lengths tile the heap");
        if(hgc_object_alive(header))
        {
            uint64_t value = *hgc_handle_at(header->handle_index);
            check(value == (uint64_t)header, "the handle of an alive object points to it without flags");
            totals->alive++;
        }
        else if(count_dead)
        {
            totals->dead_bytes += header->length;
        }
        start += header->length;
    }
}

/* The unmanaged heap: blocks tile it, neighbours know each other, free blocks are merged and listed, dead ones stacked */
static void check_unmanaged(struct walk_totals *totals)
{
    uint64_t free_listed = 0;
    for(struct hgc_block *block = hgc.free_blocks; block != NULL; block = block->next)
    {
        check((block->size & HGC_BLOCK_USED) == 0 && (block->next == NULL || block->next->prev == block),
            "the free list links free blocks both ways");
        free_listed++;
    }
    uint64_t dead_stacked = 0;
    for(struct hgc_block *block = hgc.dead_blocks; block != NULL; block = block->next)
    {
        check((block->size & HGC_BLOCK_USED) != 0, "the dead stack holds used blocks");
        dead_stacked++;
    }
    uint8_t *top = hgc.unmanaged_start + hgc.unmanaged_top;
    uint64_t previous = 0;
    uint64_t free_count = 0;
    uint64_t dead_count = 0;
    struct hgc_block *last = NULL;
    for(uint8_t *at = hgc.unmanaged_start; at < top;)
    {
        struct hgc_block *block = (struct hgc_block *)at;
        uint64_t length = hgc_block_length(block->size);
        check(length >= HGC_PAGE_SIZE && length % HGC_PAGE_SIZE == 0 && length <= (uint64_t)(top - at),
            "block lengths tile the unmanaged heap");
        check(block->previous == previous, "a block knows the size word of the block below");
        if((block->size & HGC_BLOCK_USED) == 0)
        {
            check(previous == 0 || (previous & HGC_BLOCK_USED) != 0, "free blocks are merged");
            check(mapped(at) && (block->committed != 0 || length == HGC_PAGE_SIZE || !mapped(at + HGC_PAGE_SIZE)),
                "a decommitted free block keeps only its header page");
            check(block->committed != 0 || at + length < top, "a decommitted free block is not at the top");
            free_count++;
        }
        else
        {
            struct hgc_object_header *header = (struct hgc_object_header *)(at + HGC_BLOCK_HEADER_SIZE);
            check(header->length >= HGC_OBJECT_HEADER_SIZE
                && HGC_BLOCK_HEADER_SIZE + header->length <= length, "a large object fits in its block");
            check(mapped(at + length - 1), "a used block is committed");
            if(hgc_object_alive(header))
            {
                check(*hgc_handle_at(header->handle_index) == (uint64_t)header,
                    "the handle of an alive large object points to it without flags");
                totals->alive++;
            }
            else
            {
                dead_count++;
            }
        }
        previous = block->size;
        last = block;
        at += length;
    }
    check(last == hgc.unmanaged_last, "the last block is known");
    check(free_count == free_listed, "every free block is in the free list");
    check(dead_count == dead_stacked, "every dead large object waits on the dead stack");
    check(hgc.unmanaged_top == hgc.unmanaged_size || !mapped(top), "nothing above the top is committed");
}

static void check_invariants(void)
{
    struct walk_totals totals = { 0, 0 };
    uint64_t global_size = hgc.globals->global_heap_size;
    uint64_t allocation_size = hgc.globals->allocation_heap_size;
    check(global_size + allocation_size <= hgc.lower_size, "the heaps do not overlap");
    check(allocation_size % hgc.config.allocation_region_size == 0, "the allocation heap is whole regions");
    check_objects(hgc.lower_start, hgc.lower_start + global_size, &totals, true);
    check(totals.dead_bytes == hgc_global_heap_dead_bytes(), "the dead byte counter matches the global heap");
    int64_t retired = 0;
    for(uint64_t index = 1; index <= hgc_region_count(); index++)
    {
        struct hgc_region_header *region = hgc_region(index);
        uint32_t state = hgc_region_state(region);
        check(state <= HGC_REGION_DECOMMITTED, "a region has a valid state");
        if(state == HGC_REGION_ACTIVE || state == HGC_REGION_RETIRED)
        {
            check(region->allocated_size >= HGC_REGION_HEADER_SIZE
                && region->allocated_size <= hgc.config.allocation_region_size, "a region size is inside it");
            check_objects((uint8_t *)region + HGC_REGION_HEADER_SIZE, (uint8_t *)region + region->allocated_size,
                &totals, false);
        }
        retired += state == HGC_REGION_RETIRED;
    }
    check(retired == hgc.globals->retired_region_count, "the retired region count is exact");
    check_unmanaged(&totals);
    uint64_t handles = 0;
    for(uint32_t index = 0; index < hgc_table_committed_handles(); index++)
    {
        uint64_t value = *hgc_handle_at(index);
        if(value == 0)
        {
            continue;
        }
        handles++;
        struct hgc_object_header *header = (struct hgc_object_header *)value;
        check(((uint8_t *)header >= hgc.lower_start && (uint8_t *)header < hgc_lower_end())
            || ((uint8_t *)header >= hgc.unmanaged_start + HGC_BLOCK_HEADER_SIZE
                && (uint8_t *)header < hgc.unmanaged_start + hgc.unmanaged_top), "a handle points into a heap");
        check(hgc_object_alive(header) && header->handle_index == index, "a handle points to its alive object");
    }
    check(handles == totals.alive, "every alive object has exactly one handle");
}

/* Configuration and the runtime life cycle */
static void test_init(void)
{
    struct hgc_config config = small_config();
    config.allocation_region_size = 1000;
    check(hgc_init(&config) == HGC_INVALID_CONFIG, "a region that is not whole pages is rejected");
    config = small_config();
    config.mutator_count = 0;
    check(hgc_init(&config) == HGC_INVALID_CONFIG, "no mutators is rejected");
    config = small_config();
    for(int round = 0; round < 3; round++)
    {
        check(hgc_init(&config) == HGC_OK, "init");
        check(hgc_init(&config) == HGC_ALREADY_INITIALIZED, "a second init is refused");
        check(hgc_table_committed_handles() == HGC_TABLE_COMMIT_STEP / sizeof(uint64_t),
            "init commits one 2 MiB page of handles");
        bool large = false;
        uint64_t physical;
        unsigned flags;
        check(vmm_translate((uint64_t)hgc.handle_table, &physical, &flags, &large) && large,
            "the handle table is on 2 MiB pages");
        for(uint32_t index = 0; index < config.mutator_count; index++)
        {
            check(!hgc_chunk_is_free(index) && hgc_hthread(index)->owned_chunk == index,
                "a hardware thread owns the chunk of its index");
            check(hgc_hthread(index)->region == hgc_region(index + 1), "a hardware thread has its region");
        }
        check_invariants();
        hgc_shutdown();
        check(!hgc_initialized(), "shutdown");
    }
}

/* Allocation, handles of a chunk, deletion, the handle table collection */
static void test_allocation(void)
{
    struct hgc_config config = small_config();
    check(hgc_init(&config) == HGC_OK, "init");
    struct hgc_hardware_thread *self = hgc_get_hardware_thread(0);
    enum hgc_status status;
    uint64_t *first = hgc_new(self, 100, &status);
    check(status == HGC_OK && first == hgc_handle_at(0), "the first handle is the first of the thread's chunk");
    struct hgc_object_header *header = header_of(first);
    check((uint8_t *)header == (uint8_t *)hgc_region(1) + HGC_REGION_HEADER_SIZE, "the object is first in the region");
    check(hgc_object_alive(header) && header->length == 120 && header->handle_index == 0, "the object header");
    struct hgc_access access = hgc_begin(first);
    check(access.data == (uint8_t *)header + HGC_OBJECT_HEADER_SIZE && access.counted == NULL, "fast path access");
    bool zero = true;
    for(int index = 0; index < 100; index++)
    {
        zero &= access.data[index] == 0;
    }
    hgc_end(access);
    check(zero, "a new object is zeroed");
    check(*first == (uint64_t)header, "the fast path does not change the handle");

    /* 64 handles of the chunk in order, then a new chunk: chunks 0 and 1 belong to the two threads */
    uint64_t *handles[64];
    handles[0] = first;
    for(int index = 1; index < 64; index++)
    {
        handles[index] = hgc_new(self, 8, &status);
        check(status == HGC_OK && handles[index] == hgc_handle_at((uint32_t)index), "handles of a chunk go in order");
    }
    uint64_t *next = hgc_new(self, 8, &status);
    check(status == HGC_OK && next == hgc_handle_at(2 * HGC_CHUNK_HANDLES), "a full chunk is followed by a free one");
    check(self->owned_chunk == 2, "the thread owns its new chunk");

    /* Deletion in the allocation heap: not a dead byte of the global heap */
    struct hgc_object_header *deleted = header_of(handles[5]);
    hgc_delete(self, handles[5]);
    check(*handles[5] == 0 && !hgc_object_alive(deleted), "deletion zeroes the handle and kills the object");
    check(hgc_global_heap_dead_bytes() == 0, "an object of the allocation heap is not a dead byte of the global heap");

    /* The left chunk 0 has a free handle and no owner; chunk 1 is owned */
    uint64_t freed = hgc_freed_chunk_count();
    hgc_collect_handle_table();
    check(hgc_chunk_is_free(0) && !hgc_chunk_is_free(1) && !hgc_chunk_is_free(2), "only unowned chunks with free "
        "handles are freed");
    check(hgc_freed_chunk_count() == freed + 1, "freed chunks are counted");
    check_invariants();
    hgc_shutdown();
}

/* The handle protocol (HandleOps tests of the prototype) and the slow path of the access */
static void test_protocol(void)
{
    struct hgc_config config = small_config();
    check(hgc_init(&config) == HGC_OK, "init");
    struct hgc_hardware_thread *self = hgc_get_hardware_thread(0);
    enum hgc_status status;
    uint64_t *handle = hgc_new(self, 32, &status);
    struct hgc_object_header *header = header_of(handle);
    uint8_t *other = (uint8_t *)header + 4096;

    check(!hgc_try_lock(handle, header), "no lock without RSFlag");
    check(!hgc_try_set_rs(handle, other), "RSFlag is not set on a handle of another object");
    check(hgc_try_set_rs(handle, header) && (*handle & HGC_RS_FLAG) != 0, "RSFlag is set");
    check(hgc_try_set_rs(handle, header), "RSFlag set twice");
    check(hgc_is_marked(handle, header) && !hgc_is_marked(handle, other), "marked for its object only");

    /* An access counts while RSFlag is set */
    struct hgc_access access = hgc_begin(handle);
    check(access.counted == handle && (*handle & HGC_USAGE_COUNT_MASK) == HGC_USAGE_ONE, "slow path counts");
    struct hgc_access nested = hgc_begin(handle);
    check((*handle & HGC_USAGE_COUNT_MASK) == 2 * HGC_USAGE_ONE, "nested accesses count twice");
    hgc_end(nested);
    check(hgc_try_lock(handle, header) && (*handle & HGC_GC_LOCKED) != 0, "lock keeps the usage count");
    check(!hgc_try_publish(handle, header, header), "no publish while a user counts");
    hgc_end(access);
    check((*handle & HGC_USAGE_COUNT_MASK) == 0, "the end releases the count");
    check(hgc_try_publish(handle, header, header) && *handle == (uint64_t)header, "publish clears every flag");

    check(hgc_try_set_rs(handle, header), "RSFlag again");
    hgc_clear_rs(handle, other);
    check((*handle & HGC_RS_FLAG) != 0, "RSFlag is not cleared for another object");
    hgc_clear_rs(handle, header);
    check(*handle == (uint64_t)header, "RSFlag cleared");

    hgc_delete(self, handle);
    check(!hgc_try_set_rs(handle, header) && !hgc_try_lock(handle, header), "a deleted handle is never changed");
    hgc_shutdown();
}

/* Fills the region of the thread with objects that remember their handle; returns how many */
static uint32_t fill_region(struct hgc_hardware_thread *self, uint64_t **handles, uint32_t capacity, uint32_t size)
{
    struct hgc_region_header *region = self->region;
    uint32_t count = 0;
    enum hgc_status status;
    while(count < capacity)
    {
        uint64_t *handle = hgc_new(self, size, &status);
        check(status == HGC_OK, "allocation in a fresh heap");
        struct hgc_access access = hgc_begin(handle);
        ((uint64_t *)access.data)[0] = (uint64_t)hgc_handle_index(handle);
        ((uint64_t *)access.data)[size / 8 - 1] = ~(uint64_t)hgc_handle_index(handle);
        hgc_end(access);
        handles[count++] = handle;
        if(self->region != region)
        {
            /* The last one went to the next region: the first one is retired */
            break;
        }
    }
    return count;
}

static bool data_intact(uint64_t *handle, uint32_t size)
{
    struct hgc_access access = hgc_begin(handle);
    uint64_t index = hgc_handle_index(handle);
    bool intact = ((uint64_t *)access.data)[0] == index && ((uint64_t *)access.data)[size / 8 - 1] == ~index;
    hgc_end(access);
    return intact;
}

/* Evacuation of a retired region, compaction of the global heap, decommit (GlobalHeapTests, DecommitTests) */
static void test_collection(void)
{
    struct hgc_config config = small_config();
    config.decommit_delay_ms = 0;
    check(hgc_init(&config) == HGC_OK, "init");
    struct hgc_hardware_thread *self = hgc_get_hardware_thread(0);
    enum { CAPACITY = 128, SIZE = 1000 };
    uint64_t **handles = kzalloc(CAPACITY * sizeof(uint64_t *));
    struct hgc_region_header *region = self->region;
    uint32_t count = fill_region(self, handles, CAPACITY, SIZE);
    check(count > 2 && hgc_region_state(region) == HGC_REGION_RETIRED && hgc.globals->retired_region_count == 1,
        "a full region is retired");
    /* Every other object of the retired region dies */
    uint32_t in_region = count - 1;
    uint64_t live_bytes = 0;
    for(uint32_t index = 0; index < in_region; index++)
    {
        if(index % 2 == 0)
        {
            hgc_delete(self, handles[index]);
            handles[index] = NULL;
        }
        else
        {
            live_bytes += header_of(handles[index])->length;
        }
    }
    check(hgc_collect_allocation_heap(), "the retired region is collected");
    check(hgc.globals->global_heap_size == live_bytes, "the global heap holds exactly the alive bytes");
    check(hgc.globals->retired_region_count == 0 && hgc_region_state(region) == HGC_REGION_FREE,
        "the evacuated region is free");
    for(uint32_t index = 1; index < in_region; index += 2)
    {
        check(in_global_heap(header_of(handles[index])) && data_intact(handles[index], SIZE),
            "a moved object keeps its data and its handle");
    }
    check(data_intact(handles[count - 1], SIZE), "the object of the new region stays");
    check_invariants();

    /* Region 1 is inside the heap: its body goes back, the header page stays */
    check(hgc_decommit_free_regions() == 1 && hgc_region_state(region) == HGC_REGION_DECOMMITTED,
        "a free region is decommitted");
    check(mapped(region) && !mapped((uint8_t *)region + HGC_PAGE_SIZE), "the header page stays committed");
    struct hgc_region_header *taken = hgc_take_free_region(NULL);
    check(taken == region && mapped((uint8_t *)region + config.allocation_region_size - 1),
        "a decommitted region is taken and committed again");
    hgc_set_region_state(region, HGC_REGION_FREE);

    /* Compaction: kill every other object of the global heap */
    uint64_t dead = 0;
    for(uint32_t index = 1; index < in_region; index += 4)
    {
        dead += header_of(handles[index])->length;
        hgc_delete(self, handles[index]);
        handles[index] = NULL;
    }
    check(hgc_global_heap_dead_bytes() == dead, "deletions in the global heap are counted");
    check_invariants();
    uint8_t *old_top = hgc_global_heap_top();
    hgc_collect_global_heap();
    check(hgc.globals->global_heap_size == live_bytes - dead && hgc_global_heap_dead_bytes() == 0,
        "compaction removes exactly the dead bytes");
    for(uint32_t index = 3; index < in_region; index += 4)
    {
        check(data_intact(handles[index], SIZE), "a compacted object keeps its data");
    }
    check_invariants();

    /* The free space left by the compaction is decommitted after the delay (0 here): the first call opens the window */
    hgc_decommit_free_space_now();
    check(hgc_decommit_free_space_now(), "the free space is decommitted");
    uint8_t *first_free_page = (uint8_t *)align_up((uint64_t)hgc_global_heap_top(), HGC_PAGE_SIZE);
    uint8_t *old_top_page = (uint8_t *)align_down((uint64_t)old_top, HGC_PAGE_SIZE);
    check(first_free_page < old_top_page, "the compaction freed whole pages");
    check(!mapped(first_free_page) && !mapped(old_top_page - 1), "the pages above the global heap are decommitted");
    check(mapped(hgc_global_heap_top() - 1), "the global heap stays committed");
    kfree(handles);
    hgc_shutdown();
}

/*
 * The GC waits for the safepoint of a mutator that holds an object access, and copies only after it: the mutator
 * writes into an object of a retired region for 20 ms while the boot thread, as the GC, evacuates the region
 */

struct long_writer
{
    uint64_t *handle;
    uint64_t writes;
    bool in_access;
};

static void long_writer_body(struct hgc_hardware_thread *self, void *argument)
{
    struct long_writer *writer = argument;
    enum hgc_status status;
    writer->handle = hgc_new(self, 64, &status);
    /* Fill the region, so the object is in a retired one */
    struct hgc_region_header *region = self->region;
    while(self->region == region)
    {
        hgc_new(self, 1024, &status);
    }
    struct hgc_access access = hgc_begin(writer->handle);
    __atomic_store_n(&writer->in_access, true, __ATOMIC_RELEASE);
    uint64_t end = time_now_ns() + 20000000;
    volatile uint64_t *counter = (volatile uint64_t *)access.data;
    while(time_now_ns() < end)
    {
        (*counter)++;
        writer->writes++;
    }
    hgc_end(access);
    hgc_safepoint(self);
}

/* The unmanaged heap: large objects, deletion through the GC, merging, reuse, the space given back */

static bool large_zeroed(uint64_t *handle, uint32_t size)
{
    struct hgc_access access = hgc_begin(handle);
    bool zero = access.counted == NULL;
    for(uint32_t index = 0; index < size / 8; index++)
    {
        zero &= ((uint64_t *)access.data)[index] == 0;
    }
    hgc_end(access);
    return zero;
}

static void fill_large(uint64_t *handle, uint32_t size)
{
    struct hgc_access access = hgc_begin(handle);
    memset(access.data, 0xA5, size);
    uint64_t index = hgc_handle_index(handle);
    ((uint64_t *)access.data)[0] = index;
    ((uint64_t *)access.data)[size / 8 - 1] = ~index;
    hgc_end(access);
}

static uint64_t block_bytes(uint32_t size)
{
    return align_up(HGC_BLOCK_HEADER_SIZE + align_up(HGC_OBJECT_HEADER_SIZE + size, 8), HGC_PAGE_SIZE);
}

static void test_large(void)
{
    struct hgc_config config = small_config();
    config.large_object_threshold = 32 * 1024;
    uint64_t free_pages = pmm_free_page_count();
    check(hgc_init(&config) == HGC_OK, "init");
    struct hgc_hardware_thread *self = hgc_get_hardware_thread(0);
    struct hgc_block *first = (struct hgc_block *)hgc.unmanaged_start;
    enum hgc_status status;

    /* The threshold counts the object header; an object that does not fit in a region is large too */
    uint64_t *small = hgc_new(self, 32 * 1024 - HGC_OBJECT_HEADER_SIZE, &status);
    check(status == HGC_OK && !hgc_in_unmanaged(header_of(small)), "an object at the threshold stays in a region");
    enum { A = 32 * 1024 - 8, B = 1024 * 1024, C = 3 * 1024 * 1024 + 100 };
    uint64_t *a = hgc_new(self, A, &status);
    check(status == HGC_OK && (uint8_t *)header_of(a) == (uint8_t *)first + HGC_BLOCK_HEADER_SIZE,
        "an object above the threshold starts the unmanaged heap");
    uint64_t *b = hgc_new(self, B, &status);
    uint64_t *c = hgc_new(self, C, &status);
    struct hgc_block *block_b = hgc_block_of(header_of(b));
    check(status == HGC_OK && (uint8_t *)block_b == (uint8_t *)first + block_bytes(A)
        && hgc.unmanaged_top == block_bytes(A) + block_bytes(B) + block_bytes(C), "large objects lie one after another");
    check(header_of(c)->length == align_up(HGC_OBJECT_HEADER_SIZE + C, 8) && hgc_object_alive(header_of(c)),
        "a large object has the usual header");
    check(large_zeroed(a, A) && large_zeroed(b, B) && large_zeroed(c, C), "large objects are zeroed, fast path access");
    fill_large(a, A);
    fill_large(b, B);
    fill_large(c, C);
    check_invariants();

    /* A deletion only stacks the block; the GC frees it and keeps it committed for reuse */
    hgc_delete(self, b);
    check(*b == 0 && hgc.dead_blocks == block_b, "a deleted large object waits for the GC");
    check_invariants();
    check(hgc_collect_unmanaged() == 1 && hgc.free_blocks == block_b && block_b->committed != 0
        && mapped((uint8_t *)block_b + HGC_PAGE_SIZE), "a freed block stays committed");
    check(data_intact(a, A) && data_intact(c, C), "the neighbours keep their data");
    hgc_delete(self, a);
    check(hgc_collect_unmanaged() == 1 && hgc.free_blocks == first && first->next == NULL
        && hgc_block_length(first->size) == block_bytes(A) + block_bytes(B), "free neighbours merge");
    check_invariants();

    /* First fit splits the free block; the old bytes of a committed block are cleared */
    enum { D = 40 * 1024 };
    uint64_t *d = hgc_new(self, D, &status);
    check(status == HGC_OK && (uint8_t *)header_of(d) == (uint8_t *)first + HGC_BLOCK_HEADER_SIZE,
        "a free block is reused first");
    check(large_zeroed(d, D), "a reused block is zeroed");
    fill_large(d, D);
    struct hgc_block *rest = hgc.free_blocks;
    check(rest == (struct hgc_block *)((uint8_t *)first + block_bytes(D)) && rest->committed != 0,
        "the rest of the block stays free and committed");
    check_invariants();

    /* After the delay the body goes back; a free block at the top goes back whole */
    hgc.config.decommit_delay_ms = 0;
    check(hgc_decommit_free_blocks(false) == 1 && rest->committed == 0 && mapped(rest)
        && !mapped((uint8_t *)rest + HGC_PAGE_SIZE), "after the delay a free block keeps only its header page");
    check_invariants();
    hgc_delete(self, c);
    check(hgc_collect_unmanaged() == 1 && hgc.unmanaged_top == block_bytes(D) && hgc.free_blocks == NULL
        && hgc.unmanaged_last == hgc_block_of(header_of(d)) && !mapped(rest), "a free block at the top gives its space back");
    check(data_intact(d, D), "the block below keeps its data");
    hgc_delete(self, d);
    check(hgc_collect_unmanaged() == 1 && hgc.unmanaged_top == 0 && hgc.unmanaged_last == NULL && !mapped(first),
        "the heap shrinks to nothing");
    check_invariants();

    check(hgc_new(self, UINT32_MAX - 8, &status) == NULL && status == HGC_TOO_LARGE, "a length over 32 bits is too large");
    hgc_shutdown();
    check(pmm_free_page_count() + 16 >= free_pages, "shutdown gives the memory back");

    /*
     * Without a GC thread a failed commit is out of memory, and the frames committed so far go back. Last: the page
     * tables built for the attempt stay (the vmm keeps them), so the frames are not compared after it
     */
    if(pmm_free_page_count() * HGC_PAGE_SIZE < (uint64_t)UINT32_MAX - 64)
    {
        config.decommit_delay_ms = 0;
        check(hgc_init(&config) == HGC_OK, "init");
        self = hgc_get_hardware_thread(0);
        uint64_t before = pmm_free_page_count();
        check(hgc_new(self, UINT32_MAX - 64, &status) == NULL && status == HGC_OUT_OF_MEMORY,
            "no physical memory without a GC is out of memory");
        hgc_collect_unmanaged();
        check(hgc.unmanaged_top == 0 && pmm_free_page_count() + 4096 >= before,
            "a failed large allocation gives its frames back");
        check_invariants();
        hgc_shutdown();
    }
}

static void test_safepoint_wait(void)
{
    if(cpu_count() < 2)
    {
        /* On one CPU the GC never runs during an access */
        return;
    }
    struct hgc_config config = small_config();
    check(hgc_init(&config) == HGC_OK, "init");
    struct long_writer writer = { 0 };
    hgc_start_mutator(0, long_writer_body, &writer, 1);
    while(!__atomic_load_n(&writer.in_access, __ATOMIC_ACQUIRE))
    {
        thread_yield();
    }
    uint64_t start = time_now_ns();
    check(hgc_collect_allocation_heap(), "the region is collected");
    uint64_t waited = time_now_ns() - start;
    hgc_stop_mutators();
    check(in_global_heap(header_of(writer.handle)), "the object is moved");
    struct hgc_access access = hgc_begin(writer.handle);
    uint64_t counter = *(uint64_t *)access.data;
    hgc_end(access);
    check(counter == writer.writes && writer.writes > 0, "no write is lost: the GC copies after the access ends");
    check(waited >= 5000000, "the GC waits for the end of the access");
    check_invariants();
    hgc_shutdown();
}

/* Mutators on every CPU against the GC thread */

enum { STRESS_SLOTS = 384 };

struct stress_mutator
{
    uint64_t *slots[STRESS_SLOTS];
    uint32_t sizes[STRESS_SLOTS];
    uint64_t writes[STRESS_SLOTS];      /* the counter each object holds in its second word */
    uint64_t random;
    uint64_t operations;
    uint64_t slow_accesses;
    bool failed;
    const char *failure;
};

static uint64_t next_random(uint64_t *state)
{
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return *state >> 33;
}

static void stress_body(struct hgc_hardware_thread *self, void *argument)
{
    struct stress_mutator *mutator = argument;
    while(!hgc_mutator_stop_requested() && !mutator->failed)
    {
        uint32_t slot = (uint32_t)(next_random(&mutator->random) % STRESS_SLOTS);
        uint64_t *handle = mutator->slots[slot];
        if(handle != NULL)
        {
            /* A write in place: one made to the old copy after the GC copied the object would be lost */
            uint32_t size = mutator->sizes[slot];
            struct hgc_access access = hgc_begin(handle);
            uint64_t index = hgc_handle_index(handle);
            uint64_t *data = (uint64_t *)access.data;
            uint64_t sum = 0;
            uint32_t words = size / 8 < 512 ? size / 8 : 512;
            for(uint32_t word = 0; word < words; word++)
            {
                sum += data[word];
            }
            /* The object is read, up to 4 KiB of a large one: a longer access widens the window for a wrong move */
            __asm__ volatile("" : : "r"(sum));
            if(data[0] != index || data[size / 8 - 1] != ~index || data[1] != mutator->writes[slot])
            {
                mutator->failed = true;
                mutator->failure = "an object lost its data or a write";
            }
            data[1]++;
            mutator->writes[slot]++;
            mutator->slow_accesses += access.counted != NULL;
            hgc_end(access);
            if(next_random(&mutator->random) % 2 == 0)
            {
                mutator->operations++;
                hgc_safepoint(self);
                continue;
            }
            hgc_delete(self, handle);
            mutator->slots[slot] = NULL;
        }
        uint32_t size = (uint32_t)(24 + next_random(&mutator->random) % 2048) & ~7u;
        if(next_random(&mutator->random) % 256 == 0)
        {
            /* A large object, in the unmanaged heap */
            size = (uint32_t)(64 * 1024 + next_random(&mutator->random) % (1024 * 1024)) & ~7u;
        }
        enum hgc_status status;
        handle = hgc_new(self, size, &status);
        if(handle == NULL)
        {
            mutator->failed = true;
            mutator->failure = status == HGC_OUT_OF_MEMORY ? "out of memory under backpressure" : "allocation failed";
            break;
        }
        struct hgc_access access = hgc_begin(handle);
        uint64_t index = hgc_handle_index(handle);
        ((uint64_t *)access.data)[0] = index;
        ((uint64_t *)access.data)[size / 8 - 1] = ~index;
        hgc_end(access);
        mutator->slots[slot] = handle;
        mutator->sizes[slot] = size;
        mutator->writes[slot] = 0;
        mutator->operations++;
        hgc_safepoint(self);
    }
}

static void stress(const char *name, uint64_t decommit_delay_ms, uint64_t duration_ns)
{
    uint32_t count = cpu_count();
    struct hgc_config config = hgc_config_default();
    config.lower_space_size = (uint64_t)48 << 20;
    config.allocation_region_size = (uint64_t)256 << 10;
    config.large_object_threshold = 64 * 1024;
    config.mutator_count = count > 1 ? count - 1 : 1;
    config.decommit_delay_ms = (uint32_t)decommit_delay_ms;
    check(hgc_init(&config) == HGC_OK, "init");
    struct stress_mutator *mutators = kzalloc(config.mutator_count * sizeof(struct stress_mutator));
    hgc_start_gc_thread();
    for(uint32_t index = 0; index < config.mutator_count; index++)
    {
        mutators[index].random = 0x9E3779B97F4A7C15ull * (index + 1);
        hgc_start_mutator(index, stress_body, &mutators[index], index % count);
    }
    thread_sleep_ns(duration_ns);
    hgc_stop_mutators();
    hgc_stop_gc_thread();

    uint64_t operations = 0;
    uint64_t slow = 0;
    for(uint32_t index = 0; index < config.mutator_count; index++)
    {
        if(mutators[index].failed)
        {
            panic("self-test failed: handlegc: %s: mutator %u: %s", name, index, mutators[index].failure);
        }
        operations += mutators[index].operations;
        slow += mutators[index].slow_accesses;
        for(uint32_t slot = 0; slot < STRESS_SLOTS; slot++)
        {
            if(mutators[index].slots[slot] != NULL)
            {
                check(data_intact(mutators[index].slots[slot], mutators[index].sizes[slot]),
                    "an object keeps its data after the run");
            }
        }
    }
    check_invariants();
    uint64_t moved_heap = hgc.globals->global_heap_size;
    uint64_t large = hgc_statistics.large_allocations;
    kprintf("Self-test: handlegc %s: %u mutators, %lu operations in %lu ms, %lu slow accesses, global heap %lu KiB, "
        "%lu large objects (%lu freed)\n", name, config.mutator_count, operations, duration_ns / 1000000, slow,
        moved_heap / 1024, large, hgc_statistics.large_frees);
    check(operations > 1000, "the mutators make progress");
    check(large > 0, "the mutators allocate large objects");
    kfree(mutators);
    hgc_shutdown();
}

void selftest_handlegc(void)
{
    test_init();
    test_allocation();
    test_protocol();
    test_collection();
    test_large();
    test_safepoint_wait();
    /* Page tables of the spaces and the freed thread stacks are kept for reuse, so frames are compared after a run */
    stress("stress", 1000, 300000000);
    uint64_t free_pages = pmm_free_page_count();
    stress("stress with immediate decommit", 0, 300000000);
    test_collection();
    check(pmm_free_page_count() + 16 >= free_pages, "shutdown gives the memory back");
    kprintf("Self-test: handlegc ok\n");
}
