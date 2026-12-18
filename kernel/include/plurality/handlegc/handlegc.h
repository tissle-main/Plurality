#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <plurality/safepoint.h>

/*
 * HandleGC: the port of the C# prototype (HandleGC repository, src/HandleGC) to the kernel. The decisions of the
 * prototype are kept: every reference is a stable handle in one table, two heaps in the lower space (the global heap
 * grows up from the start, the allocation heap of regions grows down from the end), one GC thread that only moves
 * objects, and the handle word [RSFlag | GCLocked | UsageCount(15) | Address(47)], changed only by CAS.
 *
 * What the kernel changes:
 * - an object access (hgc_begin .. hgc_end) disables preemption, so a mutator that is switched out is always at a
 *   safepoint, and the GC does not wait for mutators that are not running (safepoint.h);
 * - the handle table lives on 2 MiB pages: TLB misses on reads through handles were the largest cost of the prototype;
 * - no floating point in the kernel: the ratios of the configuration are percentages.
 *
 * One runtime at a time: its spaces have fixed addresses (layout.h)
 */

/*
 * Counters for the measurements (GCStatistics of the prototype). Always on, only on the paths of the GC and of the
 * waits for it, never on an object access. Written by the GC thread, except the backpressure counters
 */
#define HGC_HISTOGRAM_BUCKETS 40    /* bucket b: values in [2^(b-1), 2^b), bucket 0: zero */

enum hgc_phase
{
    HGC_PHASE_REGIONS,      /* evacuation of retired regions */
    HGC_PHASE_HANDLES,      /* handle table collection */
    HGC_PHASE_DECOMMIT,
    HGC_PHASE_COMPACTION,   /* of the global heap */
    HGC_PHASE_COUNT,
};

struct hgc_statistics
{
    uint64_t cycles;
    uint64_t busy_ns;
    uint64_t phase_ns[HGC_PHASE_COUNT];
    uint64_t moved_bytes;
    uint64_t moved_objects;
    uint64_t regions_freed;
    uint64_t region_failures;               /* no space at the top of the global heap for the alive objects */
    uint64_t safepoint_waits;
    uint64_t safepoint_wait_ns;
    uint64_t safepoint_wait_max_ns;
    uint64_t safepoint_histogram[HGC_HISTOGRAM_BUCKETS];
    uint64_t backpressure_waits;            /* mutators that waited for the GC */
    uint64_t handle_table_waits;            /* of them: for a free chunk of handles */
    uint64_t backpressure_wait_ns;
    uint64_t chunk_reservations;            /* a mutator took a new chunk of handles */
    uint64_t chunk_reservation_ns;          /* and searched the bitmap for it */
    uint64_t region_takes;                  /* a mutator took a new allocation region */
    uint64_t region_take_ns;                /* including the commit and the waits for the GC */
    /* Evacuation of allocation regions by the GC: objects walked and the time of each part */
    uint64_t region_objects;
    uint64_t region_count_ns;               /* counting the live bytes */
    uint64_t region_reserve_ns;             /* reserving and committing the space in the global heap */
    uint64_t region_mark_ns;                /* setting RSFlag, without the safepoint waits */
    uint64_t region_move_ns;
    uint64_t region_finish_ns;              /* freeing the region, returning edge regions, waking the mutators */
    /* Unmanaged heap: large objects allocated by the mutators and freed by the GC */
    uint64_t large_allocations;
    uint64_t large_frees;
    uint64_t large_freed_bytes;
};

extern struct hgc_statistics hgc_statistics;

static inline uint32_t hgc_histogram_bucket(uint64_t value)
{
    uint32_t bucket = value == 0 ? 0 : 64 - (uint32_t)__builtin_clzll(value);
    return bucket < HGC_HISTOGRAM_BUCKETS ? bucket : HGC_HISTOGRAM_BUCKETS - 1;
}

/* Handle word */
#define HGC_ADDRESS_MASK ((uint64_t)0x00007FFFFFFFFFFF)
#define HGC_USAGE_COUNT_MASK ((uint64_t)0x3FFF800000000000)
#define HGC_GC_LOCKED ((uint64_t)1 << 62)
#define HGC_RS_FLAG ((uint64_t)1 << 63)
#define HGC_USAGE_SHIFT 47
#define HGC_USAGE_ONE ((uint64_t)1 << HGC_USAGE_SHIFT)
#define HGC_MAX_USAGE_COUNT (HGC_USAGE_COUNT_MASK >> HGC_USAGE_SHIFT)

#define HGC_OBJECT_HEADER_SIZE 16u

enum hgc_status
{
    HGC_OK,
    HGC_INVALID_CONFIG,
    HGC_ALREADY_INITIALIZED,
    HGC_OUT_OF_MEMORY,      /* no space even after a full GC cycle, or no GC thread to make space */
    HGC_TOO_LARGE,          /* the object with its header does not fit in 32 bits of length */
};

/* GCConfig of the prototype; hgc_config_default gives its defaults */
struct hgc_config
{
    uint64_t lower_space_size;                  /* both heaps */
    uint64_t allocation_region_size;            /* with its 8-byte header; a multiple of 4 KiB */
    uint64_t large_object_threshold;            /* objects (with the header) above it, or not fitting in a region,
                                                   go to the unmanaged heap and never move */
    uint32_t mutator_count;                     /* hardware threads of the mutators; the GC thread is apart */
    uint32_t mark_batch_bytes;                  /* object bytes marked with RSFlag per safepoint wait */
    uint32_t global_heap_dead_percent;          /* compact the global heap above this share of dead bytes */
    uint32_t backpressure_regions_per_mutator;  /* below this free space a mutator waits for a GC cycle */
    uint32_t retired_backlog_regions_per_mutator;   /* 0 = no backlog limit */
    uint32_t retired_backlog_live_percent;      /* the backlog may also grow to this share of the alive data */
    uint32_t gc_idle_wait_ms;                   /* the GC sleeps this long between cycles without requests */
    uint32_t decommit_delay_ms;                 /* free memory is decommitted after this; UINT32_MAX = never */
    uint32_t gc_cpu;                            /* CPU of the GC thread; THREAD_ANY_CPU = the last one */
};

struct hgc_config hgc_config_default(void);

/* Reserves the spaces and gives every hardware thread a chunk of handles and a region */
enum hgc_status hgc_init(const struct hgc_config *config);

/* Stops the GC thread, then the mutators (and waits for them), and frees the memory */
void hgc_shutdown(void);

bool hgc_initialized(void);

/* Starts the GC thread: a kernel thread with high priority. There is only ever one */
void hgc_start_gc_thread(void);
bool hgc_gc_running(void);

struct hgc_hardware_thread;
typedef void (*hgc_mutator_body)(struct hgc_hardware_thread *self, void *argument);

struct hgc_hardware_thread *hgc_get_hardware_thread(uint32_t index);

/*
 * Runs the body on a new mutator thread bound to the hardware thread (THREAD_MUTATOR). The thread is parked before
 * and after the body. The body must return once hgc_mutator_stop_requested is true
 */
void hgc_start_mutator(uint32_t index, hgc_mutator_body body, void *argument, uint32_t cpu);
bool hgc_mutator_stop_requested(void);

/* Asks the mutators to stop and waits for them; the GC thread keeps running */
void hgc_stop_mutators(void);

/*
 * A new object with "size" bytes of data, zeroed; returns its handle, or NULL with the reason in *status.
 * May wait for the GC (backpressure): a safepoint, so no object access may be open
 */
uint64_t *hgc_new(struct hgc_hardware_thread *self, uint32_t size, enum hgc_status *status);

/* Deletes the object: no other access to it may exist (the ownership of the language guarantees it) */
void hgc_delete(struct hgc_hardware_thread *self, uint64_t *handle);

/* Safepoint: the mutator holds no address of an object from an access that has ended */
void hgc_safepoint(struct hgc_hardware_thread *self);

/* Marks the mutator idle (the GC does not wait for it) and running again. No access may be open while parked */
void hgc_park(struct hgc_hardware_thread *self);
void hgc_unpark(struct hgc_hardware_thread *self);

/*
 * Access to an object (ObjectAccessor.Begin / ObjectAccess.End). "data" is valid until hgc_end. No safepoint, no
 * allocation and no blocking in between: the access runs with preemption disabled
 */
struct hgc_access
{
    uint8_t *data;
    uint64_t *counted;      /* the handle whose usage count the access holds (slow path), or NULL */
};

uint64_t hgc_begin_slow(uint64_t *handle);
void hgc_end_slow(uint64_t *handle);

static inline struct hgc_access hgc_begin(uint64_t *handle)
{
    object_access_begin();
    uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if((value & HGC_RS_FLAG) != 0)
    {
        value = hgc_begin_slow(handle);
        return (struct hgc_access){ (uint8_t *)(value & HGC_ADDRESS_MASK) + HGC_OBJECT_HEADER_SIZE,
            (value & HGC_RS_FLAG) != 0 ? handle : (uint64_t *)0 };
    }
    /* Fast path: the GC does not plan to move the object. The address is valid until the access ends */
    return (struct hgc_access){ (uint8_t *)(value & HGC_ADDRESS_MASK) + HGC_OBJECT_HEADER_SIZE, (uint64_t *)0 };
}

static inline void hgc_end(struct hgc_access access)
{
    if(access.counted != 0)
    {
        hgc_end_slow(access.counted);
    }
    object_access_end();
}
