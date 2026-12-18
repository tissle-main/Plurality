#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/kheap.h>
#include <plurality/memory.h>
#include <plurality/layout.h>
#include <plurality/print.h>
#include <plurality/safepoint.h>
#include <plurality/sched.h>
#include <plurality/string.h>

/* Runtime of the prototype: configuration, initialization, mutator threads, shutdown */

struct hgc_runtime hgc;

struct mutator
{
    struct thread *thread;
    uint32_t index;
    hgc_mutator_body body;
    void *argument;
};

static struct mutator *mutators;
static bool mutator_stop_requested;

struct hgc_config hgc_config_default(void)
{
    return (struct hgc_config){
        .lower_space_size = (uint64_t)4096 * 25000,
        .allocation_region_size = (uint64_t)4096 * 250,
        .large_object_threshold = 256 * 1024,
        .mutator_count = 2,
        .mark_batch_bytes = 256 * 1024,
        .global_heap_dead_percent = 25,
        .backpressure_regions_per_mutator = 2,
        .retired_backlog_regions_per_mutator = 4,
        .retired_backlog_live_percent = 400,
        .gc_idle_wait_ms = 5,
        .decommit_delay_ms = 1000,
        .gc_cpu = THREAD_ANY_CPU,
    };
}

static bool config_valid(const struct hgc_config *config)
{
    uint64_t region = config->allocation_region_size;
    uint64_t globals = align_up(sizeof(struct hgc_globals), HGC_CACHE_LINE)
        + (uint64_t)config->mutator_count * sizeof(struct hgc_hardware_thread);
    return region >= 2 * HGC_PAGE_SIZE && region % HGC_PAGE_SIZE == 0 && region <= UINT32_MAX
        && config->lower_space_size >= region && config->lower_space_size % region == 0
        && config->lower_space_size <= HANDLEGC_LOWER_SIZE
        && config->mutator_count >= 1 && config->mutator_count <= HGC_CHUNK_COUNT
        && align_up(globals, HGC_PAGE_SIZE) + HGC_BITMAP_SIZE <= HGC_TABLE_OFFSET
        && config->large_object_threshold >= HGC_OBJECT_HEADER_SIZE
        && config->mark_batch_bytes > 0 && config->global_heap_dead_percent > 0
        && (config->gc_cpu == THREAD_ANY_CPU || config->gc_cpu < cpu_count());
}

bool hgc_initialized(void)
{
    return hgc.initialized;
}

enum hgc_status hgc_init(const struct hgc_config *config)
{
    if(hgc.initialized)
    {
        return HGC_ALREADY_INITIALIZED;
    }
    if(!config_valid(config))
    {
        return HGC_INVALID_CONFIG;
    }
    hgc.config = *config;
    hgc_gc_reset();
    __atomic_store_n(&mutator_stop_requested, false, __ATOMIC_RELEASE);
    mutators = kzalloc(config->mutator_count * sizeof(struct mutator));
    if(mutators == NULL || !hgc_spaces_init())
    {
        hgc_spaces_release();
        kfree(mutators);
        mutators = NULL;
        return HGC_OUT_OF_MEMORY;
    }
    /* Every hardware thread starts with the chunk of its index and a region */
    for(uint32_t index = 0; index < config->mutator_count; index++)
    {
        struct hgc_hardware_thread *hthread = hgc_hthread(index);
        hthread->owned_chunk = index;
        hgc_chunk_mark_occupied(index);
        hthread->region = NULL;
        if(!hgc_table_ensure_committed(index))
        {
            hgc_spaces_release();
            kfree(mutators);
            mutators = NULL;
            return HGC_OUT_OF_MEMORY;
        }
        hthread->chunk = hgc_get_chunk(index);
        hgc_chunk_scan(&hthread->chunk);
        /* A failure is not fatal: the thread takes a region on its first allocation */
        hthread->region = hgc_take_free_region(NULL);
    }
    hgc.initialized = true;
    return HGC_OK;
}

static void mutator_main(void *argument)
{
    struct mutator *mutator = argument;
    struct hgc_hardware_thread *hthread = hgc_hthread(mutator->index);
    hthread->owner = thread_current();
    safepoint_poll();
    mutator->body(hthread, mutator->argument);
    /* An exited thread is not running, so the GC does not wait for it */
}

void hgc_start_mutator(uint32_t index, hgc_mutator_body body, void *argument, uint32_t cpu)
{
    if(!hgc.initialized || index >= hgc.config.mutator_count || mutators[index].thread != NULL)
    {
        panic("handlegc: mutator %u cannot be started", index);
    }
    mutators[index] = (struct mutator){ .index = index, .body = body, .argument = argument };
    mutators[index].thread = thread_create("mutator", mutator_main, &mutators[index], THREAD_PRIORITY_NORMAL, cpu,
        THREAD_MUTATOR);
}

void hgc_stop_mutators(void)
{
    __atomic_store_n(&mutator_stop_requested, true, __ATOMIC_RELEASE);
    for(uint32_t index = 0; index < hgc.config.mutator_count; index++)
    {
        if(mutators[index].thread != NULL)
        {
            thread_join(mutators[index].thread);
            mutators[index].thread = NULL;
        }
    }
}

bool hgc_mutator_stop_requested(void)
{
    return __atomic_load_n(&mutator_stop_requested, __ATOMIC_ACQUIRE);
}

struct hgc_hardware_thread *hgc_get_hardware_thread(uint32_t index)
{
    return index < hgc.config.mutator_count ? hgc_hthread(index) : NULL;
}

void hgc_shutdown(void)
{
    if(!hgc.initialized)
    {
        return;
    }
    /* The GC first: it never works on the heap while mutators exit, and they do not need it to exit */
    hgc_stop_gc_thread();
    hgc_stop_mutators();
    kfree(mutators);
    mutators = NULL;
    hgc_spaces_release();
    hgc.initialized = false;
}

void hgc_safepoint(struct hgc_hardware_thread *self)
{
    (void)self;
    safepoint_poll();
}

void hgc_park(struct hgc_hardware_thread *self)
{
    (void)self;
    safepoint_park();
}

void hgc_unpark(struct hgc_hardware_thread *self)
{
    (void)self;
    safepoint_unpark();
}
