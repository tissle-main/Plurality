#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/spinlock.h>
#include <plurality/string.h>
#include <plurality/time.h>
#include <plurality/vmm.h>

/*
 * Unmanaged heap of HandleGC: large objects, which the GC never moves (the prototype only reserved its space).
 *
 * Blocks lie one after another from the start of the heap to its top, each a whole number of pages with a block header
 * (internal.h), so a block finds both neighbours by the lengths. Free neighbours are merged.
 *
 * Mutators allocate under the heap lock: large allocations are rare. They do not free: a deletion only pushes the block
 * on the stack of dead blocks (one CAS), and the GC thread frees and merges them in its cycle, so the deleting mutator
 * never waits for the lock or for a TLB shootdown.
 *
 * A freed block stays committed, as a free region does: under a steady load it is taken again soon, and a commit costs
 * a fault-in of every page, a decommit a shootdown IPI to every CPU per 64 pages (both measured: with decommit at once
 * the GC spent its cycle on shootdowns). A reused block is cleared with memset instead. After decommit_delay_ms the GC
 * decommits the body of a free block, or the whole block at the top, which gives its space back to the heap; when a
 * mutator finds no physical memory, the next GC cycle does it without the delay.
 *
 * The lock is a plain spinlock: decommits under it send shootdown IPIs, and a CPU that spins for it keeps interrupts
 * enabled and serves them. Only the heap code writes block headers: a used block's under the lock ("previous", when a
 * neighbour changes) and by the mutator that deletes its object ("next", on the dead stack): different words
 */

static struct hgc_block *block_at(uint8_t *address)
{
    return (struct hgc_block *)address;
}

static struct hgc_block *block_after(struct hgc_block *block)
{
    return block_at((uint8_t *)block + hgc_block_length(block->size));
}

static bool below_top(const struct hgc_block *block)
{
    return (const uint8_t *)block < hgc.unmanaged_start + hgc.unmanaged_top;
}

static void list_insert(struct hgc_block *block)
{
    block->prev = NULL;
    block->next = hgc.free_blocks;
    if(block->next != NULL)
    {
        block->next->prev = block;
    }
    hgc.free_blocks = block;
}

static void list_remove(struct hgc_block *block)
{
    if(block->prev != NULL)
    {
        block->prev->next = block->next;
    }
    else
    {
        hgc.free_blocks = block->next;
    }
    if(block->next != NULL)
    {
        block->next->prev = block->prev;
    }
}

/* Sets the size word and tells the block above, if there is one */
static void set_size(struct hgc_block *block, uint64_t size_word)
{
    block->size = size_word;
    struct hgc_block *after = block_after(block);
    if(below_top(after))
    {
        after->previous = size_word;
    }
}

void hgc_unmanaged_init(void)
{
    hgc.unmanaged_start = (uint8_t *)HANDLEGC_UPPER_BASE + HGC_UNMANAGED_OFFSET;
    hgc.unmanaged_size = HANDLEGC_UPPER_SIZE - HGC_UNMANAGED_OFFSET;
    hgc.unmanaged_top = 0;
    hgc.unmanaged_last = NULL;
    hgc.free_blocks = NULL;
    hgc.dead_blocks = NULL;
    hgc.unmanaged_pressure = false;
    hgc.unmanaged_lock = (struct spinlock)SPINLOCK_INIT;
}

void hgc_unmanaged_release(void)
{
    /* Free blocks are holes but for their header pages: the decommit skips them */
    if(hgc.unmanaged_top != 0)
    {
        vmm_decommit((uint64_t)hgc.unmanaged_start, hgc.unmanaged_top);
    }
    hgc.unmanaged_top = 0;
    hgc.unmanaged_last = NULL;
    hgc.free_blocks = NULL;
    hgc.dead_blocks = NULL;
}

/* Frees a used block and merges it with free neighbours; returns its length. Under the lock */
static uint64_t free_block_locked(struct hgc_block *block, uint64_t now)
{
    uint64_t freed = hgc_block_length(block->size);
    uint64_t length = freed;
    struct hgc_block *after = block_after(block);
    if(below_top(after) && (after->size & HGC_BLOCK_USED) == 0)
    {
        list_remove(after);
        length += hgc_block_length(after->size);
    }
    if(block->previous != 0 && (block->previous & HGC_BLOCK_USED) == 0)
    {
        struct hgc_block *before = block_at((uint8_t *)block - hgc_block_length(block->previous));
        list_remove(before);
        length += hgc_block_length(block->previous);
        block = before;
    }
    /* The block below, if any, is used: free blocks are never neighbours, so "previous" stays */
    block->committed = 1;
    block->freed_ns = now;
    set_size(block, length);
    if(!below_top(block_after(block)))
    {
        hgc.unmanaged_last = block;
    }
    list_insert(block);
    return freed;
}

/*
 * Takes a block of "length" bytes from the free list (first fit) or from the top, with its header page committed.
 * "dirty": the block may hold old bytes
 */
static struct hgc_block *take_block_locked(uint64_t length, bool *dirty)
{
    struct hgc_block *block = hgc.free_blocks;
    while(block != NULL && hgc_block_length(block->size) < length)
    {
        block = block->next;
    }
    if(block != NULL)
    {
        list_remove(block);
        *dirty = block->committed != 0;
        uint64_t have = hgc_block_length(block->size);
        /* The rest stays free if its header page can be committed; otherwise the whole block is taken */
        struct hgc_block *rest = block_at((uint8_t *)block + length);
        if(have > length && vmm_commit_missing((uint64_t)rest, HGC_PAGE_SIZE, VMM_WRITE))
        {
            bool last = !below_top(block_after(block));
            rest->previous = length | HGC_BLOCK_USED;
            rest->committed = block->committed;
            rest->freed_ns = block->freed_ns;
            set_size(rest, have - length);
            list_insert(rest);
            if(last)
            {
                hgc.unmanaged_last = rest;
            }
            have = length;
        }
        set_size(block, have | HGC_BLOCK_USED);
        return block;
    }
    if(hgc.unmanaged_size - hgc.unmanaged_top < length)
    {
        return NULL;
    }
    /* Above the top nothing is committed: fresh zeroed frames */
    block = block_at(hgc.unmanaged_start + hgc.unmanaged_top);
    if(!vmm_commit_missing((uint64_t)block, HGC_PAGE_SIZE, VMM_WRITE))
    {
        return NULL;
    }
    *dirty = false;
    block->size = length | HGC_BLOCK_USED;
    block->previous = hgc.unmanaged_last == NULL ? 0 : hgc.unmanaged_last->size;
    hgc.unmanaged_top += length;
    hgc.unmanaged_last = block;
    return block;
}

/*
 * A committed, zeroed block for an object of "object_size" bytes (with its header); returns the place of the object
 * header, or NULL when the address space or the physical memory runs out
 */
struct hgc_object_header *hgc_unmanaged_allocate(uint64_t object_size)
{
    uint64_t length = align_up(HGC_BLOCK_HEADER_SIZE + object_size, HGC_PAGE_SIZE);
    bool dirty = false;
    spinlock_lock(&hgc.unmanaged_lock);
    struct hgc_block *block = take_block_locked(length, &dirty);
    spinlock_unlock(&hgc.unmanaged_lock);
    if(block == NULL)
    {
        return NULL;
    }
    /* The block is ours: commit what is missing outside of the lock (nothing, for a block freed recently) */
    uint64_t taken = hgc_block_length(block->size);
    if(!vmm_commit_missing((uint64_t)block + HGC_PAGE_SIZE, taken - HGC_PAGE_SIZE, VMM_WRITE))
    {
        spinlock_lock(&hgc.unmanaged_lock);
        free_block_locked(block, time_now_ns());
        spinlock_unlock(&hgc.unmanaged_lock);
        return NULL;
    }
    /* Fresh frames are zero; a block freed before holds old bytes in its committed pages, at least in the header page */
    block->next = NULL;
    block->prev = NULL;
    memset((uint8_t *)block + HGC_BLOCK_HEADER_SIZE, 0,
        dirty ? object_size : HGC_PAGE_SIZE - HGC_BLOCK_HEADER_SIZE);
    return (struct hgc_object_header *)((uint8_t *)block + HGC_BLOCK_HEADER_SIZE);
}

/* Frees the block of an object that never got a handle */
void hgc_unmanaged_free(struct hgc_object_header *header)
{
    spinlock_lock(&hgc.unmanaged_lock);
    free_block_locked(hgc_block_of(header), time_now_ns());
    spinlock_unlock(&hgc.unmanaged_lock);
}

/*
 * The deleting mutator: the handle is zero and the object dead. Release: the GC that takes the stack sees both. The push
 * is the mutator's last touch of the block
 */
void hgc_unmanaged_delete(struct hgc_object_header *header)
{
    struct hgc_block *block = hgc_block_of(header);
    struct hgc_block *head = __atomic_load_n(&hgc.dead_blocks, __ATOMIC_RELAXED);
    do
    {
        block->next = head;
    }
    while(!__atomic_compare_exchange_n(&hgc.dead_blocks, &head, block, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* A mutator found no physical memory: the next GC cycle decommits every free block */
void hgc_unmanaged_request_trim(void)
{
    __atomic_store_n(&hgc.unmanaged_pressure, true, __ATOMIC_RELEASE);
}

/*
 * GC: decommits the free blocks that have stayed free for decommit_delay_ms, or all of them; returns their count. The
 * body of a block goes back, the header page stays; a free block at the top goes back whole and lowers the top
 */
uint64_t hgc_decommit_free_blocks(bool all)
{
    uint32_t delay_ms = hgc.config.decommit_delay_ms;
    if(!all && delay_ms == UINT32_MAX)
    {
        return 0;
    }
    uint64_t now = time_now_ns();
    uint64_t count = 0;
    spinlock_lock(&hgc.unmanaged_lock);
    for(struct hgc_block *block = hgc.free_blocks, *next; block != NULL; block = next)
    {
        next = block->next;
        if(block->committed == 0 || (!all && now - block->freed_ns < (uint64_t)delay_ms * 1000000))
        {
            continue;
        }
        uint64_t length = hgc_block_length(block->size);
        if(!below_top(block_after(block)))
        {
            /* The block below, if any, is used */
            list_remove(block);
            hgc.unmanaged_top = (uint64_t)((uint8_t *)block - hgc.unmanaged_start);
            hgc.unmanaged_last = block->previous == 0 ? NULL
                : block_at((uint8_t *)block - hgc_block_length(block->previous));
            vmm_decommit((uint64_t)block, length);
        }
        else
        {
            vmm_decommit((uint64_t)block + HGC_PAGE_SIZE, length - HGC_PAGE_SIZE);
            block->committed = 0;
        }
        count++;
    }
    spinlock_unlock(&hgc.unmanaged_lock);
    return count;
}

/*
 * GC: frees the blocks of the deleted large objects and decommits old free blocks; returns the count freed. The stack is
 * taken whole, so pushes need no protection from ABA. The lock is taken per block: an allocation waits for one at most
 */
uint64_t hgc_collect_unmanaged(void)
{
    struct hgc_block *dead = __atomic_exchange_n(&hgc.dead_blocks, NULL, __ATOMIC_ACQUIRE);
    uint64_t now = time_now_ns();
    uint64_t count = 0;
    uint64_t bytes = 0;
    while(dead != NULL)
    {
        struct hgc_block *next = dead->next;
        spinlock_lock(&hgc.unmanaged_lock);
        bytes += free_block_locked(dead, now);
        spinlock_unlock(&hgc.unmanaged_lock);
        count++;
        dead = next;
    }
    if(count != 0)
    {
        __atomic_add_fetch(&hgc_statistics.large_freed_bytes, bytes, __ATOMIC_RELAXED);
        /* Last: a mutator that waits for memory compares this counter */
        __atomic_add_fetch(&hgc_statistics.large_frees, count, __ATOMIC_RELEASE);
    }
    hgc_decommit_free_blocks(__atomic_exchange_n(&hgc.unmanaged_pressure, false, __ATOMIC_ACQUIRE));
    return count;
}
