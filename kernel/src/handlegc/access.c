#include <stdbool.h>
#include <stdint.h>

#include <plurality/handlegc/internal.h>
#include <plurality/io.h>
#include <plurality/print.h>

/*
 * The handle protocol: ObjectAccessor (slow path, deletion) and HandleOps (the GC's CAS loops) of the prototype.
 * Every GC operation first checks that the handle still points to the expected object: a handle deleted (zeroed) or
 * given to another object (ABA) has another address, so the GC never changes a handle it no longer owns
 */

static bool points_to(uint64_t value, const void *expected)
{
    return expected != NULL && (value & HGC_ADDRESS_MASK) == ((uint64_t)expected & HGC_ADDRESS_MASK);
}

static bool compare_exchange(uint64_t *handle, uint64_t expected, uint64_t desired)
{
    return __atomic_compare_exchange_n(handle, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

bool hgc_try_set_rs(uint64_t *handle, const void *expected)
{
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if(!points_to(value, expected))
        {
            return false;
        }
        if((value & HGC_RS_FLAG) != 0 || compare_exchange(handle, value, value | HGC_RS_FLAG))
        {
            return true;
        }
    }
}

bool hgc_try_lock(uint64_t *handle, const void *expected)
{
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if(!points_to(value, expected) || (value & HGC_RS_FLAG) == 0)
        {
            /* RSFlag goes away only by deletion (handle = 0) or by the GC itself */
            return false;
        }
        if((value & HGC_GC_LOCKED) != 0)
        {
            panic("handlegc: handle %p is already locked: there must be only one GC thread", (void *)handle);
        }
        if(compare_exchange(handle, value, value | HGC_GC_LOCKED))
        {
            return true;
        }
    }
}

bool hgc_try_publish(uint64_t *handle, const void *old_address, const void *new_address)
{
    /* While GCLocked nobody else changes the handle, so the expected value is exact. A full fence: the copied bytes are
     * visible before the new address */
    uint64_t expected = HGC_RS_FLAG | HGC_GC_LOCKED | ((uint64_t)old_address & HGC_ADDRESS_MASK);
    return compare_exchange(handle, expected, (uint64_t)new_address & HGC_ADDRESS_MASK);
}

void hgc_clear_rs(uint64_t *handle, const void *expected)
{
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if(!points_to(value, expected) || (value & HGC_RS_FLAG) == 0)
        {
            return;
        }
        if(compare_exchange(handle, value, value & ~HGC_RS_FLAG))
        {
            return;
        }
    }
}

void hgc_decrement_usage(uint64_t *handle)
{
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if((value & HGC_USAGE_COUNT_MASK) == 0)
        {
            panic("handlegc: usage count of handle %p decremented below zero", (void *)handle);
        }
        if(compare_exchange(handle, value, value - HGC_USAGE_ONE))
        {
            return;
        }
    }
}

bool hgc_is_marked(uint64_t *handle, const void *expected)
{
    uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    return points_to(value, expected) && (value & HGC_RS_FLAG) != 0;
}

void hgc_wait_for_unlock(uint64_t *handle)
{
    while((__atomic_load_n(handle, __ATOMIC_ACQUIRE) & HGC_GC_LOCKED) != 0)
    {
        cpu_pause();
    }
}

/*
 * RSFlag is set: the GC plans to move the object or moves it now. Returns the handle word the access is based on:
 * RSFlag set if the access holds the usage count, clear if the fast path opened again.
 * Runs with preemption disabled (hgc_begin): the GC on another CPU finishes the copy, and on this CPU it cannot be
 * in the middle of one
 */
uint64_t hgc_begin_slow(uint64_t *handle)
{
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if((value & HGC_RS_FLAG) == 0)
        {
            return value;
        }
        if((value & HGC_GC_LOCKED) != 0)
        {
            /* The GC may set RSFlag again right after publishing: read the handle again */
            hgc_wait_for_unlock(handle);
            continue;
        }
        if(((value & HGC_USAGE_COUNT_MASK) >> HGC_USAGE_SHIFT) == HGC_MAX_USAGE_COUNT)
        {
            /* An increment would carry into GCLocked */
            cpu_pause();
            continue;
        }
        if(compare_exchange(handle, value, value + HGC_USAGE_ONE))
        {
            return value;
        }
    }
}

void hgc_end_slow(uint64_t *handle)
{
    hgc_decrement_usage(handle);
}

/*
 * DeleteObject. Preemption is disabled from the zeroing of the handle to "Alive = false": the GC treats the memory as
 * free once the handle is zero, and waits for a safepoint before reusing it, so the mutator must not be switched out
 * (which counts as a safepoint) in between
 */
void hgc_delete(struct hgc_hardware_thread *self, uint64_t *handle)
{
    preempt_disable();
    for(;;)
    {
        uint64_t value = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
        if((value & HGC_GC_LOCKED) != 0)
        {
            hgc_wait_for_unlock(handle);
            continue;
        }
        if((value & HGC_USAGE_COUNT_MASK) != 0)
        {
            panic("handlegc: object of handle %p deleted while other mutators use it", (void *)handle);
        }
        if(!compare_exchange(handle, value, 0))
        {
            continue;
        }
        struct hgc_object_header *header = (struct hgc_object_header *)(value & HGC_ADDRESS_MASK);
        if(hgc_in_unmanaged(header))
        {
            /* A large object: the GC frees its block once the block is on the dead stack */
            __atomic_and_fetch(&header->raw, ~HGC_OBJECT_ALIVE, __ATOMIC_RELAXED);
            hgc_unmanaged_delete(header);
            break;
        }
        /* Counted before the header goes dead: after that the GC may reclaim the object */
        if((uint64_t)((uint8_t *)header - hgc.lower_start)
            < __atomic_load_n(&hgc.globals->global_heap_size, __ATOMIC_ACQUIRE))
        {
            __atomic_store_n(&self->global_heap_dead_bytes, self->global_heap_dead_bytes + header->length,
                __ATOMIC_RELEASE);
        }
        /* The last write of the mutator to the object */
        __atomic_and_fetch(&header->raw, ~HGC_OBJECT_ALIVE, __ATOMIC_RELEASE);
        break;
    }
    preempt_enable();
}
