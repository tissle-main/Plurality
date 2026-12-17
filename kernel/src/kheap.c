#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/kheap.h>
#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/spinlock.h>
#include <plurality/string.h>
#include <plurality/vmm.h>

enum
{
    SMALLEST_CLASS = 16,
    CLASS_COUNT = 7,                /* 16, 32, ..., 1024 */
    SLAB_HEADER_SIZE = 80,          /* sizeof(struct slab) rounded up to 16: objects start here */
    MAX_OBJECTS_PER_SLAB = 256,
    LARGE_HEADER_SIZE = 16,
};

_Static_assert(SMALLEST_CLASS << (CLASS_COUNT - 1) == KHEAP_LARGEST_SMALL, "size classes end at the largest small size");

#define SLAB_MAGIC 0x534C4142u      /* "SLAB" */
#define LARGE_MAGIC 0x4C415247u     /* "LARG" */

/* Header at the start of every slab frame. A slab is in the partial list of its cache, cached as empty, or full */
struct slab
{
    struct slab *next;
    struct slab *prev;
    struct cache *cache;
    uint32_t magic;
    uint16_t used;
    uint16_t capacity;
    void *free_list;
    uint64_t allocated[MAX_OBJECTS_PER_SLAB / 64];     /* bit per object: 1 = handed out */
};

_Static_assert(sizeof(struct slab) <= SLAB_HEADER_SIZE, "slab header fits before the objects");

struct cache
{
    struct spinlock lock;
    size_t size;
    struct slab *partial;
    struct slab *empty;     /* one empty slab is kept, so alloc-free at a boundary does not return the frame each time */
};

/* Header at the start of a large allocation; the pointer handed out follows it */
struct large_header
{
    uint32_t magic;
    uint32_t pages;
    uint64_t reserved;
};

_Static_assert(sizeof(struct large_header) == LARGE_HEADER_SIZE, "large header keeps 16-byte alignment");

static struct cache caches[CLASS_COUNT];
static bool initialized;
static struct spinlock init_lock = SPINLOCK_INIT;

static struct spinlock large_lock = SPINLOCK_INIT;
static uint64_t large_next = KERNEL_HEAP_BASE;

static void ensure_initialized(void)
{
    if(__atomic_load_n(&initialized, __ATOMIC_ACQUIRE))
    {
        return;
    }
    spinlock_lock(&init_lock);
    if(!initialized)
    {
        for(int index = 0; index < CLASS_COUNT; index++)
        {
            caches[index] = (struct cache){ .lock = SPINLOCK_INIT, .size = (size_t)SMALLEST_CLASS << index };
        }
        __atomic_store_n(&initialized, true, __ATOMIC_RELEASE);
    }
    spinlock_unlock(&init_lock);
}

static int class_of(size_t size)
{
    int index = 0;
    while(((size_t)SMALLEST_CLASS << index) < size)
    {
        index++;
    }
    return index;
}

static void list_push(struct slab **head, struct slab *slab)
{
    slab->prev = NULL;
    slab->next = *head;
    if(*head != NULL)
    {
        (*head)->prev = slab;
    }
    *head = slab;
}

static void list_remove(struct slab **head, struct slab *slab)
{
    if(slab->prev != NULL)
    {
        slab->prev->next = slab->next;
    }
    else
    {
        *head = slab->next;
    }
    if(slab->next != NULL)
    {
        slab->next->prev = slab->prev;
    }
    slab->next = NULL;
    slab->prev = NULL;
}

static uint8_t *slab_objects(struct slab *slab)
{
    return (uint8_t *)slab + SLAB_HEADER_SIZE;
}

/* A new slab with every object on its free list, or NULL if no frame is free */
static struct slab *slab_create(struct cache *cache)
{
    uint64_t frame = pmm_alloc_page();
    if(frame == 0)
    {
        return NULL;
    }
    struct slab *slab = phys_to_virt(frame);
    memset(slab, 0, SLAB_HEADER_SIZE);
    slab->cache = cache;
    slab->magic = SLAB_MAGIC;
    slab->capacity = (uint16_t)((PAGE_SIZE - SLAB_HEADER_SIZE) / cache->size);
    /* Free list in address order: the first allocations are next to each other */
    for(int index = slab->capacity - 1; index >= 0; index--)
    {
        void **object = (void **)(slab_objects(slab) + (size_t)index * cache->size);
        *object = slab->free_list;
        slab->free_list = object;
    }
    return slab;
}

static void *small_alloc(struct cache *cache)
{
    spinlock_lock(&cache->lock);
    struct slab *slab = cache->partial;
    if(slab == NULL)
    {
        slab = cache->empty;
        cache->empty = NULL;
        if(slab == NULL)
        {
            slab = slab_create(cache);
            if(slab == NULL)
            {
                spinlock_unlock(&cache->lock);
                return NULL;
            }
        }
        list_push(&cache->partial, slab);
    }

    void **object = slab->free_list;
    slab->free_list = *object;
    size_t index = ((uint8_t *)object - slab_objects(slab)) / cache->size;
    slab->allocated[index / 64] |= (uint64_t)1 << (index % 64);
    slab->used++;
    if(slab->used == slab->capacity)
    {
        /* Full: in no list until an object comes back */
        list_remove(&cache->partial, slab);
    }
    spinlock_unlock(&cache->lock);
    return object;
}

static void small_free(void *pointer)
{
    uint64_t address = (uint64_t)pointer;
    uint64_t page = align_down(address, PAGE_SIZE);
    if(page < hhdm_offset || !pmm_owns(page - hhdm_offset))
    {
        panic("kheap: free of a pointer it did not hand out: %p", pointer);
    }
    struct slab *slab = (struct slab *)page;
    if(slab->magic != SLAB_MAGIC)
    {
        panic("kheap: free of a pointer it did not hand out (no slab): %p", pointer);
    }
    struct cache *cache = slab->cache;
    uint64_t offset = address - (uint64_t)slab_objects(slab);
    if(address < (uint64_t)slab_objects(slab) || offset % cache->size != 0 || offset / cache->size >= slab->capacity)
    {
        panic("kheap: free of a pointer inside an object: %p", pointer);
    }
    size_t index = offset / cache->size;

    spinlock_lock(&cache->lock);
    uint64_t bit = (uint64_t)1 << (index % 64);
    if((slab->allocated[index / 64] & bit) == 0)
    {
        spinlock_unlock(&cache->lock);
        panic("kheap: double free of %p", pointer);
    }
    slab->allocated[index / 64] &= ~bit;
    memset(pointer, KHEAP_POISON, cache->size);
    *(void **)pointer = slab->free_list;
    slab->free_list = pointer;
    if(slab->used == slab->capacity)
    {
        list_push(&cache->partial, slab);
    }
    slab->used--;

    struct slab *release = NULL;
    if(slab->used == 0)
    {
        list_remove(&cache->partial, slab);
        if(cache->empty == NULL)
        {
            cache->empty = slab;
        }
        else
        {
            slab->magic = 0;
            release = slab;
        }
    }
    spinlock_unlock(&cache->lock);
    if(release != NULL)
    {
        pmm_free_page((uint64_t)release - hhdm_offset);
    }
}

static void *large_alloc(size_t size)
{
    uint64_t pages = align_up(size + LARGE_HEADER_SIZE, PAGE_SIZE) / PAGE_SIZE;
    if(pages > UINT32_MAX)
    {
        return NULL;
    }
    /* Virtual space is never reused yet: 256 GiB of it lasts long at two or more pages per allocation */
    spinlock_lock(&large_lock);
    uint64_t base = large_next;
    if(base + (pages + 1) * PAGE_SIZE > KERNEL_HEAP_BASE + KERNEL_HEAP_SIZE)
    {
        spinlock_unlock(&large_lock);
        return NULL;
    }
    large_next = base + (pages + 1) * PAGE_SIZE;
    spinlock_unlock(&large_lock);

    if(!vmm_commit(base, pages * PAGE_SIZE, VMM_WRITE))
    {
        return NULL;
    }
    struct large_header *header = (struct large_header *)base;
    header->magic = LARGE_MAGIC;
    header->pages = (uint32_t)pages;
    return (uint8_t *)base + LARGE_HEADER_SIZE;
}

static struct large_header *large_header_of(const void *pointer)
{
    uint64_t base = (uint64_t)pointer - LARGE_HEADER_SIZE;
    uint64_t physical;
    unsigned flags;
    bool large;
    /* A freed allocation is unmapped: check before reading its header */
    if(base % PAGE_SIZE != 0 || !vmm_translate(base, &physical, &flags, &large))
    {
        panic("kheap: double free or a pointer it did not hand out: %p", pointer);
    }
    struct large_header *header = (struct large_header *)base;
    if(header->magic != LARGE_MAGIC)
    {
        panic("kheap: free of a pointer it did not hand out (no large header): %p", pointer);
    }
    return header;
}

static bool in_large_region(const void *pointer)
{
    return (uint64_t)pointer >= KERNEL_HEAP_BASE && (uint64_t)pointer < KERNEL_HEAP_BASE + KERNEL_HEAP_SIZE;
}

void *kmalloc(size_t size)
{
    if(size == 0)
    {
        return NULL;
    }
    if(size > KHEAP_LARGEST_SMALL)
    {
        return large_alloc(size);
    }
    ensure_initialized();
    return small_alloc(&caches[class_of(size)]);
}

void *kzalloc(size_t size)
{
    void *pointer = kmalloc(size);
    if(pointer != NULL)
    {
        memset(pointer, 0, size);
    }
    return pointer;
}

void kfree(void *pointer)
{
    if(pointer == NULL)
    {
        return;
    }
    if(in_large_region(pointer))
    {
        struct large_header *header = large_header_of(pointer);
        uint64_t pages = header->pages;
        header->magic = 0;
        vmm_decommit((uint64_t)header, pages * PAGE_SIZE);
        return;
    }
    small_free(pointer);
}

size_t kmalloc_usable_size(const void *pointer)
{
    if(in_large_region(pointer))
    {
        return large_header_of(pointer)->pages * PAGE_SIZE - LARGE_HEADER_SIZE;
    }
    const struct slab *slab = (const struct slab *)align_down((uint64_t)pointer, PAGE_SIZE);
    if(slab->magic != SLAB_MAGIC)
    {
        panic("kheap: size of a pointer it did not hand out: %p", pointer);
    }
    return slab->cache->size;
}
