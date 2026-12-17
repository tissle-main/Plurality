#include <stdint.h>

#include <plurality/kstack.h>
#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/print.h>
#include <plurality/spinlock.h>
#include <plurality/vmm.h>

static struct spinlock lock = SPINLOCK_INIT;
static uint64_t next_slot;
/* Freed stacks, linked through the last word of each */
static uint64_t free_top;

uint64_t kernel_stack_allocate(void)
{
    spinlock_lock(&lock);
    uint64_t reused = free_top;
    if(reused != 0)
    {
        free_top = *(uint64_t *)(reused - 8);
        spinlock_unlock(&lock);
        return reused;
    }
    uint64_t slot = next_slot++;
    spinlock_unlock(&lock);
    if((slot + 1) * KERNEL_STACK_SLOT > KERNEL_STACKS_SIZE)
    {
        panic("kstack: the stack region is full");
    }
    /* The first page of the slot is the guard: never mapped */
    uint64_t bottom = KERNEL_STACKS_BASE + slot * KERNEL_STACK_SLOT + PAGE_SIZE;
    if(!vmm_commit(bottom, KERNEL_STACK_SIZE, VMM_WRITE))
    {
        panic("kstack: no memory for a kernel stack");
    }
    return bottom + KERNEL_STACK_SIZE;
}

void kernel_stack_free(uint64_t stack_top)
{
    if(!kernel_stack_contains(stack_top - 8))
    {
        panic("kstack: free of %016lx, not a kernel stack", stack_top);
    }
    spinlock_lock(&lock);
    *(uint64_t *)(stack_top - 8) = free_top;
    free_top = stack_top;
    spinlock_unlock(&lock);
}

int kernel_stack_contains(uint64_t address)
{
    return address >= KERNEL_STACKS_BASE && address < KERNEL_STACKS_BASE + KERNEL_STACKS_SIZE;
}
