#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/handlegc.h>
#include <plurality/layout.h>
#include <plurality/spinlock.h>

/*
 * Internals of HandleGC, shared by its files. The names follow the prototype: LAS = lower address space (heaps),
 * UAS = upper address space (globals, hardware threads, handle table)
 */

struct thread;

#define HGC_PAGE_SIZE ((uint64_t)4096)
#define HGC_CACHE_LINE 64

/* Upper space: [Globals | hardware threads] [chunk bitmap] ... [handle table at the next 2 MiB boundary] */
#define HGC_BITMAP_SIZE ((uint64_t)4096)
#define HGC_HANDLE_TABLE_SIZE (HGC_BITMAP_SIZE * 4096)                  /* 16 MiB, 2^21 handles */
#define HGC_HANDLE_COUNT ((uint32_t)(HGC_HANDLE_TABLE_SIZE / sizeof(uint64_t)))
#define HGC_HANDLE_INDEX_MASK (HGC_HANDLE_COUNT - 1)
#define HGC_CHUNK_HANDLES 64u
#define HGC_CHUNK_COUNT ((uint32_t)(HGC_BITMAP_SIZE * 8))
#define HGC_CHUNK_INDEX_MASK (HGC_CHUNK_COUNT - 1)
#define HGC_BITMAP_WORDS ((uint32_t)(HGC_BITMAP_SIZE / sizeof(uint64_t)))
#define HGC_BITMAP_WORD_MASK (HGC_BITMAP_WORDS - 1)
/* The table is committed from its start in steps of one 2 MiB page */
#define HGC_TABLE_COMMIT_STEP ((uint64_t)2 * 1024 * 1024)
#define HGC_TABLE_OFFSET HGC_TABLE_COMMIT_STEP

/*
 * Unmanaged heap: after the handle table, to the end of the upper space. Addresses stay below 2^47, so a handle holds
 * them. Blocks of whole pages, each with a block header, then the object header the handle points to
 */
#define HGC_UNMANAGED_OFFSET (HGC_TABLE_OFFSET + HGC_HANDLE_TABLE_SIZE)
#define HGC_BLOCK_HEADER_SIZE 48u
#define HGC_BLOCK_USED ((uint64_t)1 << 63)

/*
 * MemoryBlockHeader of the prototype's README: the size words are [used | length], length with the header and a
 * multiple of the page. "previous" is the size word of the block below (0 for the first block), so a freed block
 * finds its lower neighbour. "next" and "prev" link a free block in the free list; a used block whose object was
 * deleted is linked by "next" in the stack of dead blocks until the GC frees it. A free block stays committed for
 * decommit_delay_ms after "freed_ns", as a free region does; "committed" says its body may still hold pages (and old
 * bytes). The header page of a block is always committed
 */
struct hgc_block
{
    uint64_t size;
    uint64_t previous;
    struct hgc_block *next;
    struct hgc_block *prev;
    uint64_t freed_ns;
    uint64_t committed;
};

_Static_assert(sizeof(struct hgc_block) == HGC_BLOCK_HEADER_SIZE, "block header layout");

/* Spectre v1: the masks keep a mispredicted index inside the table, so the counts are powers of two */
_Static_assert((HGC_HANDLE_COUNT & HGC_HANDLE_INDEX_MASK) == 0, "handle count is a power of two");
_Static_assert((HGC_CHUNK_COUNT & HGC_CHUNK_INDEX_MASK) == 0, "chunk count is a power of two");
_Static_assert((HGC_BITMAP_WORDS & HGC_BITMAP_WORD_MASK) == 0, "bitmap word count is a power of two");
_Static_assert(HGC_CHUNK_COUNT * HGC_CHUNK_HANDLES == HGC_HANDLE_COUNT, "the bitmap covers the table exactly");

#define HGC_NO_CHUNK UINT32_MAX
#define HGC_REGION_HEADER_SIZE 8u

enum hgc_region_state
{
    HGC_REGION_FREE,
    HGC_REGION_ACTIVE,          /* owned by a mutator, or claimed by the GC */
    HGC_REGION_RETIRED,         /* full, waits for evacuation */
    HGC_REGION_DECOMMITTED,     /* free, and its pages except the header page are given back */
};

struct hgc_region_header
{
    uint32_t state;
    uint32_t allocated_size;    /* with the header */
};

#define HGC_OBJECT_ALIVE ((uint64_t)1 << 63)

struct hgc_object_header
{
    uint64_t raw;               /* Alive | TypeAddress */
    uint32_t length;            /* with the header */
    uint32_t handle_index;
};

_Static_assert(sizeof(struct hgc_object_header) == HGC_OBJECT_HEADER_SIZE, "object header layout");

/* 64 handles of the table. Allocation from it is done only by its owner */
struct hgc_chunk
{
    uint64_t *first_handle;     /* NULL: no chunk */
    uint32_t first_index;
    uint64_t free_bitmap;       /* bit 1 = the handle is free, as of the last scan */
};

struct hgc_hardware_thread
{
    struct hgc_chunk chunk;
    struct hgc_region_header *region;   /* NULL after a failed attempt to take one */
    uint32_t owned_chunk;               /* read by the GC to skip owned chunks */
    uint64_t global_heap_dead_bytes;    /* only grows; written only by the owner */
    struct thread *owner;               /* the mutator thread; the GC skips it while it is not running */
} __attribute__((aligned(HGC_CACHE_LINE)));

/* The safepoint epoch and the parked flags are the scheduler's (safepoint.h): it knows which mutators run */
struct hgc_globals
{
    struct hgc_hardware_thread *hardware_threads;
    uint32_t mutator_count;
    uint64_t global_heap_size;
    uint64_t allocation_heap_size;
    struct spinlock allocation_heap_lock;
    int64_t retired_region_count;       /* a hint for the backlog limit */
};

/* The runtime: what the prototype keeps in static classes */
struct hgc_runtime
{
    struct hgc_config config;
    bool initialized;
    uint8_t *lower_start;
    uint64_t lower_size;
    uint8_t *uncommitted_low;           /* under allocation_heap_lock */
    uint8_t *uncommitted_high;
    struct hgc_globals *globals;
    uint64_t *handle_bitmap;
    uint64_t *handle_table;
    uint64_t table_committed;           /* bytes from the start of the table; under table_lock */
    struct spinlock table_lock;
    uint64_t *region_freed_ns;          /* by region index; the GC thread only */
    /* Unmanaged heap. Everything but the dead stack is under unmanaged_lock */
    uint8_t *unmanaged_start;
    uint64_t unmanaged_size;            /* reserved */
    uint64_t unmanaged_top;             /* bytes in blocks from the start; above it nothing is committed */
    struct hgc_block *unmanaged_last;   /* the block just below the top, or NULL */
    struct hgc_block *free_blocks;
    struct hgc_block *dead_blocks;      /* pushed by the deleting mutators with CAS, taken whole by the GC */
    bool unmanaged_pressure;            /* a mutator found no memory: the GC decommits free blocks without the delay */
    struct spinlock unmanaged_lock;
};

extern struct hgc_runtime hgc;

/* Handle table, with masked indexes (Spectre v1) */

static inline uint64_t *hgc_handle_at(uint32_t index)
{
    return hgc.handle_table + (index & HGC_HANDLE_INDEX_MASK);
}

static inline uint32_t hgc_handle_index(const uint64_t *handle)
{
    return (uint32_t)(handle - hgc.handle_table);
}

static inline uint64_t *hgc_bitmap_word(uint32_t word_index)
{
    return hgc.handle_bitmap + (word_index & HGC_BITMAP_WORD_MASK);
}

static inline struct hgc_hardware_thread *hgc_hthread(uint32_t index)
{
    return hgc.globals->hardware_threads + index;
}

static inline uint8_t *hgc_lower_end(void)
{
    return hgc.lower_start + hgc.lower_size;
}

static inline uint8_t *hgc_global_heap_top(void)
{
    return hgc.lower_start + __atomic_load_n(&hgc.globals->global_heap_size, __ATOMIC_ACQUIRE);
}

static inline uint64_t hgc_free_space(void)
{
    return hgc.lower_size - __atomic_load_n(&hgc.globals->global_heap_size, __ATOMIC_ACQUIRE)
        - __atomic_load_n(&hgc.globals->allocation_heap_size, __ATOMIC_ACQUIRE);
}

static inline uint32_t hgc_region_state(struct hgc_region_header *header)
{
    return __atomic_load_n(&header->state, __ATOMIC_ACQUIRE);
}

static inline void hgc_set_region_state(struct hgc_region_header *header, uint32_t state)
{
    __atomic_store_n(&header->state, state, __ATOMIC_RELEASE);
}

static inline bool hgc_claim_region(struct hgc_region_header *header, uint32_t expected)
{
    return __atomic_compare_exchange_n(&header->state, &expected, HGC_REGION_ACTIVE, false, __ATOMIC_ACQ_REL,
        __ATOMIC_ACQUIRE);
}

static inline bool hgc_object_alive(const struct hgc_object_header *header)
{
    return (__atomic_load_n(&header->raw, __ATOMIC_ACQUIRE) & HGC_OBJECT_ALIVE) != 0;
}

/* space.c: the spaces, the handle table and its bitmap, the allocation heap */
bool hgc_spaces_init(void);
void hgc_spaces_release(void);
void hgc_mark_uncommitted(uint8_t *start, uint8_t *end);
void hgc_take_uncommitted(uint8_t *start, uint8_t *end, uint8_t **commit_start, uint8_t **commit_end);
bool hgc_commit(uint8_t *start, uint8_t *end);
void hgc_decommit_free_space(uint8_t *start, uint8_t *end);
bool hgc_table_ensure_committed(uint32_t chunk_index);
uint32_t hgc_table_committed_handles(void);
bool hgc_chunk_mark_occupied(uint32_t chunk_index);
void hgc_chunk_mark_free(uint32_t chunk_index);
bool hgc_chunk_is_free(uint32_t chunk_index);
struct hgc_chunk hgc_get_chunk(uint32_t chunk_index);
bool hgc_chunk_scan(struct hgc_chunk *chunk);
bool hgc_reserve_free_chunk(struct hgc_hardware_thread *self, struct hgc_chunk *chunk);
uint64_t hgc_region_count(void);
struct hgc_region_header *hgc_region(uint64_t index);
uint64_t hgc_region_index(struct hgc_region_header *header);
struct hgc_region_header *hgc_take_free_region(struct hgc_hardware_thread *self);
int64_t hgc_retired_limit(void);
bool hgc_return_edge_regions(void);
void hgc_decommit_region_body(struct hgc_region_header *header);
void hgc_lock_heaps(void);
void hgc_unlock_heaps(void);

static inline bool hgc_in_unmanaged(const void *address)
{
    return (const uint8_t *)address >= hgc.unmanaged_start
        && (const uint8_t *)address < hgc.unmanaged_start + hgc.unmanaged_size;
}

static inline uint64_t hgc_block_length(uint64_t size_word)
{
    return size_word & ~HGC_BLOCK_USED;
}

static inline struct hgc_block *hgc_block_of(const struct hgc_object_header *header)
{
    return (struct hgc_block *)((uint8_t *)header - HGC_BLOCK_HEADER_SIZE);
}

/* unmanaged.c: the unmanaged heap of large objects */
void hgc_unmanaged_init(void);
void hgc_unmanaged_release(void);
struct hgc_object_header *hgc_unmanaged_allocate(uint64_t object_size);
void hgc_unmanaged_free(struct hgc_object_header *header);
void hgc_unmanaged_delete(struct hgc_object_header *header);
void hgc_unmanaged_request_trim(void);
uint64_t hgc_collect_unmanaged(void);
uint64_t hgc_decommit_free_blocks(bool all);

/* access.c: the handle protocol */
bool hgc_try_set_rs(uint64_t *handle, const void *expected);
bool hgc_try_lock(uint64_t *handle, const void *expected);
bool hgc_try_publish(uint64_t *handle, const void *old_address, const void *new_address);
void hgc_clear_rs(uint64_t *handle, const void *expected);
void hgc_decrement_usage(uint64_t *handle);
bool hgc_is_marked(uint64_t *handle, const void *expected);
void hgc_wait_for_unlock(uint64_t *handle);

/* gc.c: the collector, the GC thread, safepoints */
void hgc_gc_reset(void);
void hgc_wait_for_safepoints(void);
uint64_t hgc_global_heap_dead_bytes(void);
uint64_t hgc_reclaim_count(void);
uint64_t hgc_freed_chunk_count(void);
void hgc_wait_for_cycle(struct hgc_hardware_thread *self);
void hgc_wait_for_retired_regions(struct hgc_hardware_thread *self, int64_t limit);
void hgc_stop_gc_thread(void);
bool hgc_collect_allocation_heap(void);
bool hgc_collect_allocation_region(struct hgc_region_header *region);
void hgc_collect_global_heap(void);
void hgc_collect_handle_table(void);
uint32_t hgc_decommit_free_regions(void);
bool hgc_decommit_free_space_now(void);
void hgc_run_cycle(void);
void hgc_check_gc_thread(void);
