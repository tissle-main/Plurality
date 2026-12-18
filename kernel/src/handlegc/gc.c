#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/io.h>
#include <plurality/print.h>
#include <plurality/safepoint.h>
#include <plurality/sched.h>
#include <plurality/string.h>
#include <plurality/time.h>

/*
 * The collector: GarbageCollector and GCThread of the prototype. There is no mark phase (ownership decides the
 * lifetime) and no reference update (handles are stable): the GC only moves alive objects, from retired regions of
 * the allocation heap to the top of the global heap, and compacts the global heap
 */

struct hgc_statistics hgc_statistics;

/* A counter of the GC thread: one writer, read by the measurements on other CPUs */
static void add_statistic(uint64_t *counter, uint64_t value)
{
    __atomic_store_n(counter, *counter + value, __ATOMIC_RELAXED);
}

static struct thread *gc_owner;         /* the only thread allowed to run the GC; NULL until the first call */
static uint64_t reclaim_count;          /* a region freed or the global heap shrunk */
static uint64_t freed_chunk_count;
static uint64_t reclaimed_dead_bytes;   /* GC thread only */
static uint64_t free_space_window_start;
static uint8_t *free_space_stable_low;
static uint8_t *free_space_stable_high;

/* GC thread */
static struct thread *gc_thread;
static bool gc_running;
static bool gc_stop_requested;
static uint32_t cycle_requested;
static uint64_t started_cycles;
static uint64_t completed_cycles;
static struct waitqueue requests = WAITQUEUE_INIT;
/* Mutators that wait for the GC: woken when a cycle completes, a region is freed or the GC stops */
static struct waitqueue progress = WAITQUEUE_INIT;

void hgc_gc_reset(void)
{
    gc_owner = NULL;
    __atomic_store_n(&reclaimed_dead_bytes, 0, __ATOMIC_RELEASE);
    free_space_window_start = 0;
    started_cycles = 0;
    completed_cycles = 0;
    memset(&hgc_statistics, 0, sizeof(hgc_statistics));
    cycle_requested = 0;
    gc_stop_requested = false;
}

/* Main invariant: there is always only one GC thread. The first thread that runs the GC becomes its owner */
void hgc_check_gc_thread(void)
{
    struct thread *current = thread_current();
    struct thread *owner = NULL;
    if(!__atomic_compare_exchange_n(&gc_owner, &owner, current, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
        && owner != current)
    {
        panic("handlegc: GC is owned by thread %lu, but was called from thread %lu", owner->id, current->id);
    }
}

uint64_t hgc_reclaim_count(void)
{
    return __atomic_load_n(&reclaim_count, __ATOMIC_ACQUIRE);
}

uint64_t hgc_freed_chunk_count(void)
{
    return __atomic_load_n(&freed_chunk_count, __ATOMIC_ACQUIRE);
}

void hgc_wait_for_safepoints(void)
{
    uint64_t start = time_now_ns();
    safepoint_wait(safepoint_epoch_advance());
    uint64_t waited = time_now_ns() - start;
    add_statistic(&hgc_statistics.safepoint_waits, 1);
    add_statistic(&hgc_statistics.safepoint_wait_ns, waited);
    add_statistic(&hgc_statistics.safepoint_histogram[hgc_histogram_bucket(waited)], 1);
    if(waited > hgc_statistics.safepoint_wait_max_ns)
    {
        __atomic_store_n(&hgc_statistics.safepoint_wait_max_ns, waited, __ATOMIC_RELAXED);
    }
}

/* Deleted by the mutators minus removed by compaction: exact when no mutator runs, a hint while they do */
uint64_t hgc_global_heap_dead_bytes(void)
{
    uint64_t deleted = 0;
    for(uint32_t index = 0; index < hgc.globals->mutator_count; index++)
    {
        deleted += __atomic_load_n(&hgc_hthread(index)->global_heap_dead_bytes, __ATOMIC_ACQUIRE);
    }
    uint64_t reclaimed = __atomic_load_n(&reclaimed_dead_bytes, __ATOMIC_ACQUIRE);
    return deleted > reclaimed ? deleted - reclaimed : 0;
}

/* Marking and moving */

/*
 * Sets RSFlag on the alive objects from the start while their size fits in the batch; at least one. Returns the end
 * of the batch: every alive object before it is marked or deleted
 */
static uint8_t *mark_batch(uint8_t *start, uint8_t *end)
{
    uint64_t batch_bytes = hgc.config.mark_batch_bytes;
    uint64_t marked_bytes = 0;
    uint8_t *address = start;
    while(address < end)
    {
        struct hgc_object_header *header = (struct hgc_object_header *)address;
        uint32_t length = header->length;
        if(!hgc_object_alive(header))
        {
            address += length;
            continue;
        }
        if(marked_bytes > 0 && marked_bytes + length > batch_bytes)
        {
            break;
        }
        address += length;
        /* Fails if the object was deleted after reading Alive: the handle is zero or belongs to another object */
        if(hgc_try_set_rs(hgc_handle_at(header->handle_index), header))
        {
            marked_bytes += length;
        }
    }
    return address;
}

/*
 * Deletion zeroes the handle and then writes Alive = false. The GC treats the memory as free after the first write;
 * a safepoint wait makes sure the second one is done before the memory is overwritten
 */
static void wait_for_pending_deletion(bool *pending_deletion)
{
    if(*pending_deletion)
    {
        hgc_wait_for_safepoints();
        *pending_deletion = false;
    }
}

/*
 * Moves one marked object after the safepoint wait. Never waits for safepoints while holding GCLocked: a mutator
 * that waits for the unlock does not reach a safepoint (the deadlock found by the protocol model of the prototype).
 * Returns false if the object was deleted, so its memory is free
 */
static bool try_move_object(struct hgc_object_header *header, uint8_t *destination, bool *pending_deletion)
{
    if(!hgc_object_alive(header))
    {
        return false;
    }
    uint64_t *handle = hgc_handle_at(header->handle_index);
    if(*pending_deletion && hgc_is_marked(handle, header))
    {
        wait_for_pending_deletion(pending_deletion);
    }
    if(!hgc_try_lock(handle, header))
    {
        *pending_deletion = true;
        return false;
    }
    /* Slow-path users that counted before the lock run with preemption disabled on other CPUs: they finish soon */
    while((__atomic_load_n(handle, __ATOMIC_ACQUIRE) & HGC_USAGE_COUNT_MASK) != 0)
    {
        cpu_pause();
    }
    uint32_t length = header->length;
    memmove(destination, header, length);
    if(!hgc_try_publish(handle, header, destination))
    {
        /* The handle changed while locked: nobody references the copy */
        __atomic_and_fetch(&((struct hgc_object_header *)destination)->raw, ~HGC_OBJECT_ALIVE, __ATOMIC_RELEASE);
        return false;
    }
    add_statistic(&hgc_statistics.moved_bytes, length);
    add_statistic(&hgc_statistics.moved_objects, 1);
    return true;
}

/* Global heap */

void hgc_collect_global_heap(void)
{
    hgc_check_gc_thread();
    uint8_t *start = hgc.lower_start;
    uint8_t *end = hgc_global_heap_top();
    uint8_t *destination = start;
    bool pending_deletion = false;
    /* Alive objects at the start stay where they are */
    while(destination == start && start < end)
    {
        struct hgc_object_header *header = (struct hgc_object_header *)start;
        start += header->length;
        if(hgc_object_alive(header))
        {
            destination = start;
        }
    }
    while(start < end)
    {
        uint8_t *batch_end = mark_batch(start, end);
        hgc_wait_for_safepoints();
        while(start < batch_end)
        {
            struct hgc_object_header *header = (struct hgc_object_header *)start;
            uint32_t length = header->length;
            start += length;
            /* The destination is below the source: the copy overwrites only the object and processed memory */
            if(try_move_object(header, destination, &pending_deletion))
            {
                destination += length;
            }
        }
    }
    wait_for_pending_deletion(&pending_deletion);
    __atomic_store_n(&reclaimed_dead_bytes, reclaimed_dead_bytes + (uint64_t)(end - destination), __ATOMIC_RELEASE);
    /* Only the GC writes the size; shrinking only adds free space, so a stale bigger value is safe */
    uint64_t new_size = (uint64_t)(destination - hgc.lower_start);
    if(new_size < hgc.globals->global_heap_size)
    {
        __atomic_add_fetch(&reclaim_count, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&hgc.globals->global_heap_size, new_size, __ATOMIC_RELEASE);
}

/* Allocation heap */

static uint64_t count_live_bytes(uint8_t *start, uint8_t *end)
{
    uint64_t live = 0;
    uint64_t objects = 0;
    while(start < end)
    {
        struct hgc_object_header *header = (struct hgc_object_header *)start;
        if(hgc_object_alive(header))
        {
            live += header->length;
        }
        start += header->length;
        objects++;
    }
    add_statistic(&hgc_statistics.region_objects, objects);
    return live;
}

/* Adds the time since *mark to the counter and moves the mark */
static void add_time(uint64_t *counter, uint64_t *mark)
{
    uint64_t now = time_now_ns();
    add_statistic(counter, now - *mark);
    *mark = now;
}

bool hgc_collect_allocation_region(struct hgc_region_header *region)
{
    hgc_check_gc_thread();
    struct hgc_globals *globals = hgc.globals;
    uint8_t *start = (uint8_t *)region + HGC_REGION_HEADER_SIZE;
    uint8_t *end = (uint8_t *)region + region->allocated_size;
    uint64_t mark = time_now_ns();
    /* Retired: no new objects, Alive only goes to false, so the bytes to move can only be fewer */
    uint64_t live_bytes = count_live_bytes(start, end);
    add_time(&hgc_statistics.region_count_ns, &mark);

    /* Reserve the space at the top of the global heap under the lock of the region growth: they never overlap */
    hgc_lock_heaps();
    if(hgc_free_space() < live_bytes)
    {
        hgc_unlock_heaps();
        add_statistic(&hgc_statistics.region_failures, 1);
        return false;
    }
    uint8_t *reservation = hgc_global_heap_top();
    __atomic_store_n(&globals->global_heap_size, globals->global_heap_size + live_bytes, __ATOMIC_RELEASE);
    uint8_t *commit_start;
    uint8_t *commit_end;
    hgc_take_uncommitted(reservation, reservation + live_bytes, &commit_start, &commit_end);
    hgc_unlock_heaps();
    /* The reservation belongs to the GC now, and only the GC decommits free space: commit outside of the lock */
    if(!hgc_commit(commit_start, commit_end))
    {
        hgc_lock_heaps();
        hgc_mark_uncommitted(commit_start, commit_end);
        __atomic_store_n(&globals->global_heap_size, globals->global_heap_size - live_bytes, __ATOMIC_RELEASE);
        hgc_unlock_heaps();
        return false;
    }
    add_time(&hgc_statistics.region_reserve_ns, &mark);

    uint8_t *destination = reservation;
    bool pending_deletion = false;
    while(start < end)
    {
        uint8_t *batch_end = mark_batch(start, end);
        add_time(&hgc_statistics.region_mark_ns, &mark);
        hgc_wait_for_safepoints();
        mark = time_now_ns();
        while(start < batch_end)
        {
            struct hgc_object_header *header = (struct hgc_object_header *)start;
            uint32_t length = header->length;
            start += length;
            if(try_move_object(header, destination, &pending_deletion))
            {
                destination += length;
            }
        }
        add_time(&hgc_statistics.region_move_ns, &mark);
    }
    /* Give back the tail of the reservation: objects deleted meanwhile. Only the GC grows the global heap */
    uint64_t moved = (uint64_t)(destination - reservation);
    if(moved > live_bytes)
    {
        panic("handlegc: moved %lu bytes, but only %lu were alive", moved, live_bytes);
    }
    if(moved < live_bytes)
    {
        __atomic_store_n(&globals->global_heap_size, globals->global_heap_size - (live_bytes - moved), __ATOMIC_RELEASE);
    }
    wait_for_pending_deletion(&pending_deletion);

    /* Free: allocated_size first, a mutator that claims the region reads it right after */
    hgc.region_freed_ns[hgc_region_index(region)] = time_now_ns();
    region->allocated_size = HGC_REGION_HEADER_SIZE;
    hgc_set_region_state(region, HGC_REGION_FREE);
    __atomic_add_fetch(&reclaim_count, 1, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&globals->retired_region_count, 1, __ATOMIC_RELEASE);
    add_statistic(&hgc_statistics.regions_freed, 1);
    if(hgc_return_edge_regions())
    {
        /* Mutators with a stale region count may still read the headers of the returned regions */
        hgc_wait_for_safepoints();
    }
    waitqueue_wake_all(&progress);
    add_time(&hgc_statistics.region_finish_ns, &mark);
    return true;
}

/*
 * From the edge (the lowest region, next to the free space) inward: evacuating the edge region returns the space it
 * takes. Walking from the far end spent the gap on inner regions and livelocked under overload in the prototype
 */
bool hgc_collect_allocation_heap(void)
{
    hgc_check_gc_thread();
    bool success = true;
    for(uint64_t index = hgc_region_count(); index >= 1; index--)
    {
        struct hgc_region_header *header = hgc_region(index);
        if(hgc_region_state(header) == HGC_REGION_RETIRED)
        {
            success &= hgc_collect_allocation_region(header);
        }
    }
    return success;
}

/* Handle table: an occupied chunk without an owner and with free handles becomes free */
void hgc_collect_handle_table(void)
{
    hgc_check_gc_thread();
    struct hgc_globals *globals = hgc.globals;
    for(uint32_t word_index = 0; word_index < HGC_BITMAP_WORDS; word_index++)
    {
        uint64_t occupied = ~__atomic_load_n(hgc_bitmap_word(word_index), __ATOMIC_ACQUIRE);
        while(occupied != 0)
        {
            uint32_t chunk_index = word_index * 64 + (uint32_t)__builtin_ctzll(occupied);
            occupied &= occupied - 1;
            /* The owner is published before the bit is cleared (hgc_reserve_free_chunk), and read after it here */
            bool owned = false;
            for(uint32_t index = 0; index < globals->mutator_count && !owned; index++)
            {
                owned = __atomic_load_n(&hgc_hthread(index)->owned_chunk, __ATOMIC_SEQ_CST) == chunk_index;
            }
            if(owned)
            {
                continue;
            }
            if((chunk_index + 1) * HGC_CHUNK_HANDLES > hgc_table_committed_handles())
            {
                panic("handlegc: occupied chunk %u is not committed", chunk_index);
            }
            struct hgc_chunk chunk = hgc_get_chunk(chunk_index);
            if(hgc_chunk_scan(&chunk))
            {
                hgc_chunk_mark_free(chunk_index);
                __atomic_add_fetch(&freed_chunk_count, 1, __ATOMIC_RELEASE);
            }
        }
    }
}

/* Decommit */

static uint64_t decommit_delay_ns(void)
{
    return (uint64_t)hgc.config.decommit_delay_ms * 1000000;
}

/* A free region inside the heap gives its pages back; its header page stays, so no safepoint wait is needed */
uint32_t hgc_decommit_free_regions(void)
{
    hgc_check_gc_thread();
    if(hgc.config.decommit_delay_ms == UINT32_MAX)
    {
        return 0;
    }
    uint64_t now = time_now_ns();
    uint32_t decommitted = 0;
    for(uint64_t index = 1, count = hgc_region_count(); index <= count; index++)
    {
        struct hgc_region_header *header = hgc_region(index);
        if(hgc_region_state(header) != HGC_REGION_FREE || now - hgc.region_freed_ns[index] < decommit_delay_ns())
        {
            continue;
        }
        if(!hgc_claim_region(header, HGC_REGION_FREE))
        {
            continue;
        }
        hgc_decommit_region_body(header);
        hgc_set_region_state(header, HGC_REGION_DECOMMITTED);
        decommitted++;
    }
    return decommitted;
}

static void start_free_space_window(uint64_t now, uint8_t *low, uint8_t *high)
{
    free_space_window_start = now;
    free_space_stable_low = low;
    free_space_stable_high = high;
}

/*
 * Decommits the part of the free space between the heaps that stayed free for the whole delay: under a steady load
 * returned regions are taken again within milliseconds, and a commit costs a page fault per page
 */
bool hgc_decommit_free_space_now(void)
{
    hgc_check_gc_thread();
    if(hgc.config.decommit_delay_ms == UINT32_MAX)
    {
        return false;
    }
    uint8_t *low = hgc_global_heap_top();
    uint8_t *high = hgc_lower_end() - __atomic_load_n(&hgc.globals->allocation_heap_size, __ATOMIC_ACQUIRE);
    uint64_t now = time_now_ns();
    if(free_space_window_start == 0)
    {
        start_free_space_window(now, low, high);
        return false;
    }
    free_space_stable_low = low > free_space_stable_low ? low : free_space_stable_low;
    free_space_stable_high = high < free_space_stable_high ? high : free_space_stable_high;
    if(now - free_space_window_start < decommit_delay_ns())
    {
        return false;
    }
    /*
     * Under the lock no heap grows into the range meanwhile; growth commits it again. The lock keeps interrupts
     * enabled, so the shootdown IPIs of vmm_decommit are served by every CPU, including one that waits for the lock
     */
    bool decommitted = false;
    hgc_lock_heaps();
    low = hgc_global_heap_top();
    high = hgc_lower_end() - hgc.globals->allocation_heap_size;
    uint8_t *start = free_space_stable_low > low ? free_space_stable_low : low;
    uint8_t *end = free_space_stable_high < high ? free_space_stable_high : high;
    if(end > start)
    {
        hgc_decommit_free_space(start, end);
        decommitted = true;
    }
    hgc_unlock_heaps();
    start_free_space_window(now, low, high);
    return decommitted;
}

/* Cycle */

/* Adds the time since *mark to the phase and moves the mark */
static void end_phase(enum hgc_phase phase, uint64_t *mark)
{
    uint64_t now = time_now_ns();
    add_statistic(&hgc_statistics.phase_ns[phase], now - *mark);
    *mark = now;
}

void hgc_run_cycle(void)
{
    uint64_t mark = time_now_ns();
    bool reserved = hgc_collect_allocation_heap();
    end_phase(HGC_PHASE_REGIONS, &mark);
    hgc_decommit_free_regions();
    hgc_decommit_free_space_now();
    /* Freeing large objects is mostly their decommit */
    hgc_collect_unmanaged();
    end_phase(HGC_PHASE_DECOMMIT, &mark);
    hgc_collect_handle_table();
    end_phase(HGC_PHASE_HANDLES, &mark);
    /* Compact when a region did not fit in the free space, or when the dead share passes the threshold */
    uint64_t size = __atomic_load_n(&hgc.globals->global_heap_size, __ATOMIC_ACQUIRE);
    bool compact = !reserved
        || (size != 0 && hgc_global_heap_dead_bytes() > size / 100 * hgc.config.global_heap_dead_percent);
    if(compact)
    {
        hgc_collect_global_heap();
        end_phase(HGC_PHASE_COMPACTION, &mark);
        if(!reserved)
        {
            /* Compaction freed space: retry the regions that did not fit */
            hgc_collect_allocation_heap();
            end_phase(HGC_PHASE_REGIONS, &mark);
        }
    }
}

static bool cycle_requested_or_stop(void *argument)
{
    (void)argument;
    return __atomic_load_n(&cycle_requested, __ATOMIC_ACQUIRE) != 0
        || __atomic_load_n(&gc_stop_requested, __ATOMIC_ACQUIRE);
}

static void gc_thread_main(void *argument)
{
    (void)argument;
    while(!__atomic_load_n(&gc_stop_requested, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&cycle_requested, 0, __ATOMIC_RELEASE);
        __atomic_add_fetch(&started_cycles, 1, __ATOMIC_SEQ_CST);
        uint64_t start = time_now_ns();
        hgc_run_cycle();
        add_statistic(&hgc_statistics.busy_ns, time_now_ns() - start);
        add_statistic(&hgc_statistics.cycles, 1);
        __atomic_add_fetch(&completed_cycles, 1, __ATOMIC_SEQ_CST);
        waitqueue_wake_all(&progress);
        waitqueue_wait(&requests, cycle_requested_or_stop, NULL, (uint64_t)hgc.config.gc_idle_wait_ms * 1000000);
    }
}

void hgc_start_gc_thread(void)
{
    if(!hgc.initialized)
    {
        panic("handlegc: the GC thread is started before hgc_init");
    }
    if(gc_thread != NULL)
    {
        panic("handlegc: the GC thread is already started: there must be only one");
    }
    gc_stop_requested = false;
    uint32_t cpu = hgc.config.gc_cpu == THREAD_ANY_CPU ? cpu_count() - 1 : hgc.config.gc_cpu;
    __atomic_store_n(&gc_running, true, __ATOMIC_RELEASE);
    gc_thread = thread_create("handlegc", gc_thread_main, NULL, THREAD_PRIORITY_HIGH, cpu, 0);
}

bool hgc_gc_running(void)
{
    return __atomic_load_n(&gc_running, __ATOMIC_ACQUIRE);
}

static void request_cycle(void)
{
    __atomic_store_n(&cycle_requested, 1, __ATOMIC_RELEASE);
    waitqueue_wake_all(&requests);
}

void hgc_stop_gc_thread(void)
{
    if(gc_thread == NULL)
    {
        return;
    }
    __atomic_store_n(&gc_stop_requested, true, __ATOMIC_RELEASE);
    request_cycle();
    thread_join(gc_thread);
    gc_thread = NULL;
    __atomic_store_n(&gc_running, false, __ATOMIC_RELEASE);
    /* Mutators that wait for a cycle see that no GC runs */
    waitqueue_wake_all(&progress);
}

struct cycle_wait
{
    uint64_t target;
    int64_t retired_limit;      /* 0: wait for the cycle only */
};

static bool cycle_done(void *argument)
{
    const struct cycle_wait *wait = argument;
    if(!__atomic_load_n(&gc_running, __ATOMIC_ACQUIRE)
        || __atomic_load_n(&completed_cycles, __ATOMIC_ACQUIRE) >= wait->target)
    {
        return true;
    }
    return wait->retired_limit != 0
        && __atomic_load_n(&hgc.globals->retired_region_count, __ATOMIC_ACQUIRE) < wait->retired_limit;
}

static void wait_for_gc(struct hgc_hardware_thread *self, int64_t retired_limit)
{
    (void)self;
    /* A full cycle that starts after this request: the one in progress may have passed the region already */
    struct cycle_wait wait = { __atomic_load_n(&started_cycles, __ATOMIC_SEQ_CST) + 1, retired_limit };
    uint64_t start = time_now_ns();
    safepoint_park();
    request_cycle();
    waitqueue_wait(&progress, cycle_done, &wait, 0);
    safepoint_unpark();
    __atomic_add_fetch(&hgc_statistics.backpressure_waits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&hgc_statistics.backpressure_wait_ns, time_now_ns() - start, __ATOMIC_RELAXED);
}

void hgc_wait_for_cycle(struct hgc_hardware_thread *self)
{
    wait_for_gc(self, 0);
}

/* The backlog of retired regions is over the limit: wait until it falls below it, but not longer than one cycle */
void hgc_wait_for_retired_regions(struct hgc_hardware_thread *self, int64_t limit)
{
    wait_for_gc(self, limit > 0 ? limit : 1);
}
