#include <stdbool.h>
#include <stdint.h>

#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/selftest.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

/*
 * The faulting instructions are written in assembly with fixed registers, so their length is known
 * and the handler can resume right after them
 */
enum
{
    LENGTH_UD2 = 2,             /* 0f 0b */
    LENGTH_LOAD_RAX = 3,        /* movq (%rax), %rax: 48 8b 00 */
    LENGTH_DIV_RCX = 3,         /* divq %rcx: 48 f7 f1 */
};

/* Non-canonical: bits 63..47 differ, so the access faults with #GP before any page walk */
#define NON_CANONICAL_ADDRESS 0x0000800000000000ull

/*
 * Higher-half address the kernel never maps: below the kernel image (top 2 GiB), above any direct map Limine builds
 * (it maps at most the physical memory, 0xffff8000_00000000 + up to a few TiB here)
 */
#define UNMAPPED_ADDRESS 0xFFFFFE0000000000ull

static void check(bool condition, const char *what)
{
    if(!condition)
    {
        panic("self-test failed: %s", what);
    }
}

void selftest_exceptions(void)
{
    uint64_t error_code;
    uint64_t cr2;

    exception_expect(VECTOR_INVALID_OPCODE, LENGTH_UD2);
    __asm__ volatile("ud2" : : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "ud2 raises #UD");

    /* A trap: RIP already points past int3 */
    exception_expect(VECTOR_BREAKPOINT, 0);
    __asm__ volatile("int3" : : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "int3 raises #BP");

    exception_expect(VECTOR_DIVIDE_ERROR, LENGTH_DIV_RCX);
    __asm__ volatile("xorl %%edx, %%edx\n movl $1, %%eax\n xorl %%ecx, %%ecx\n divq %%rcx"
        : : : "rax", "rcx", "rdx", "memory");
    check(exception_expected_hit(&error_code, &cr2), "division by zero raises #DE");

    uint64_t address = NON_CANONICAL_ADDRESS;
    exception_expect(VECTOR_GENERAL_PROTECTION, LENGTH_LOAD_RAX);
    __asm__ volatile("movq (%%rax), %%rax" : "+a"(address) : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "non-canonical access raises #GP");

    address = UNMAPPED_ADDRESS;
    exception_expect(VECTOR_PAGE_FAULT, LENGTH_LOAD_RAX);
    __asm__ volatile("movq (%%rax), %%rax" : "+a"(address) : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "unmapped access raises #PF");
    check(cr2 == UNMAPPED_ADDRESS, "#PF reports the address in CR2");
    check((error_code & 0x7) == 0, "#PF error code: not present, read, kernel mode");

    kprintf("Self-test: exceptions ok (#UD, #BP, #DE, #GP, #PF)\n");
}

/*
 * Taken frames are kept in a list threaded through the frames themselves: word 0 holds the next frame, word 1 the frame's
 * own address. The second word catches two allocations of one frame: the later write would not match
 */
static uint64_t push_frame(uint64_t list, uint64_t frame)
{
    uint64_t *words = phys_to_virt(frame);
    words[0] = list;
    words[1] = frame;
    return frame;
}

static uint64_t check_and_count(uint64_t list, uint64_t alignment)
{
    uint64_t count = 0;
    for(uint64_t frame = list; frame != 0; frame = ((uint64_t *)phys_to_virt(frame))[0])
    {
        check(frame % alignment == 0, "frame is aligned");
        check(pmm_owns(frame) && pmm_owns(frame + alignment - 1), "frame is owned by the manager");
        check(((uint64_t *)phys_to_virt(frame))[1] == frame, "frame is handed out only once");
        count++;
    }
    return count;
}

void selftest_pmm(void)
{
    uint64_t free_at_start = pmm_free_page_count();
    check(free_at_start > PAGES_PER_LARGE_PAGE, "some memory is free");

    /* Every 4 KiB frame */
    uint64_t list = 0;
    uint64_t taken = 0;
    for(uint64_t frame = pmm_alloc_page(); frame != 0; frame = pmm_alloc_page())
    {
        list = push_frame(list, frame);
        taken++;
    }
    check(taken == free_at_start, "every free 4 KiB frame can be taken");
    check(pmm_free_page_count() == 0, "nothing is free after taking everything");
    check(pmm_alloc_large_page() == 0, "no 2 MiB frame when nothing is free");
    check(check_and_count(list, PAGE_SIZE) == taken, "the list holds every taken frame");
    while(list != 0)
    {
        uint64_t next = ((uint64_t *)phys_to_virt(list))[0];
        pmm_free_page(list);
        list = next;
    }
    check(pmm_free_page_count() == free_at_start, "every 4 KiB frame comes back");

    /* Every 2 MiB frame, while one 4 KiB frame is held: no large frame may contain it */
    uint64_t held = pmm_alloc_page();
    uint64_t large_count = 0;
    for(uint64_t frame = pmm_alloc_large_page(); frame != 0; frame = pmm_alloc_large_page())
    {
        check(align_down(held, LARGE_PAGE_SIZE) != frame, "a 2 MiB frame never contains a used 4 KiB frame");
        list = push_frame(list, frame);
        large_count++;
    }
    check(large_count > 0, "some 2 MiB frame is free");
    check(check_and_count(list, LARGE_PAGE_SIZE) == large_count, "the list holds every taken 2 MiB frame");
    check(pmm_free_page_count() == free_at_start - 1 - large_count * PAGES_PER_LARGE_PAGE, "2 MiB frames are counted");
    while(list != 0)
    {
        uint64_t next = ((uint64_t *)phys_to_virt(list))[0];
        pmm_free_large_page(list);
        list = next;
    }
    pmm_free_page(held);
    check(pmm_free_page_count() == free_at_start, "every 2 MiB frame comes back");

    /* A 2 MiB frame returned page by page is a 2 MiB frame again */
    uint64_t large = pmm_alloc_large_page();
    for(uint64_t offset = 0; offset < LARGE_PAGE_SIZE; offset += PAGE_SIZE)
    {
        pmm_free_page(large + offset);
    }
    check(pmm_free_page_count() == free_at_start, "a 2 MiB frame can be freed in 4 KiB frames");
    uint64_t again = pmm_alloc_large_page();
    check(again != 0, "the freed 4 KiB frames form a 2 MiB frame again");
    pmm_free_large_page(again);

    kprintf("Self-test: physical memory ok (%lu frames of 4 KiB, %lu of 2 MiB)\n", taken, large_count);
}

void selftest_crash(int kind)
{
    switch(kind)
    {
        case 1:
            kprintf("Crash test: ud2 nobody expects\n");
            __asm__ volatile("ud2");
            break;
        case 2:
            kprintf("Crash test: push to an unmapped stack\n");
            __asm__ volatile("movq %0, %%rsp\n pushq %%rax" : : "r"(UNMAPPED_ADDRESS + 4096) : "memory");
            break;
        case 3:
        {
            kprintf("Crash test: double free of a physical frame\n");
            uint64_t frame = pmm_alloc_page();
            pmm_free_page(frame);
            pmm_free_page(frame);
            break;
        }
        default:
            panic("unknown crash test %d", kind);
    }
}
