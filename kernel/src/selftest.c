#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include <plurality/kheap.h>
#include <plurality/kstack.h>
#include <plurality/layout.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/safepoint.h>
#include <plurality/sched.h>
#include <plurality/selftest.h>
#include <plurality/smp.h>
#include <plurality/spinlock.h>
#include <plurality/string.h>
#include <plurality/time.h>
#include <plurality/vmm.h>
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
    LENGTH_STORE_CL = 2,        /* movb %cl, (%rax): 88 08 */
};

/* Page fault error code bits */
enum
{
    PF_PRESENT = 1 << 0,
    PF_WRITE = 1 << 1,
    PF_INSTRUCTION_FETCH = 1 << 4,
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

/* Reads one byte; a fault must be expected by the caller */
static void probe_read(uint64_t address)
{
    __asm__ volatile("movq (%%rax), %%rax" : "+a"(address) : : "memory");
}

/* Writes one byte (the value already there would be fine, but a fault is expected) */
static void probe_write(uint64_t address)
{
    __asm__ volatile("movb %%cl, (%%rax)" : : "a"(address), "c"(0) : "memory");
}

/* Expects a page fault on a read or write of the address, with the given error code bits */
static void expect_page_fault(uint64_t address, bool write, uint64_t error_bits, const char *what)
{
    uint64_t error_code;
    uint64_t cr2;
    exception_expect(VECTOR_PAGE_FAULT, write ? LENGTH_STORE_CL : LENGTH_LOAD_RAX);
    write ? probe_write(address) : probe_read(address);
    check(exception_expected_hit(&error_code, &cr2), what);
    check(cr2 == address, "the page fault reports the address");
    check((error_code & (PF_PRESENT | PF_WRITE | PF_INSTRUCTION_FETCH)) == error_bits, what);
}

/* "ret": the test calls it on a page without the execute permission */
static uint8_t return_instruction[16] = { 0xC3 };

void selftest_vmm(void)
{
    uint64_t physical;
    unsigned flags;
    bool large;

    /* Kernel sections */
    check(vmm_translate((uint64_t)&selftest_vmm, &physical, &flags, &large), "kernel text is mapped");
    check(flags == VMM_EXECUTE, "kernel text is executable and not writable");
    expect_page_fault((uint64_t)&selftest_vmm, true, PF_PRESENT | PF_WRITE, "a write to the kernel text faults");
    static const char constant[] = "read-only";
    check(vmm_translate((uint64_t)constant, &physical, &flags, &large) && flags == 0, "kernel rodata is read-only");
    expect_page_fault((uint64_t)constant, true, PF_PRESENT | PF_WRITE, "a write to the kernel rodata faults");
    check(vmm_translate((uint64_t)return_instruction, &physical, &flags, &large) && flags == VMM_WRITE,
        "kernel data is writable and not executable");

    uint64_t error_code;
    uint64_t cr2;
    uint64_t target = (uint64_t)return_instruction;
    exception_expect(VECTOR_PAGE_FAULT, EXCEPTION_RESUME_RETURN);
    __asm__ volatile("call *%%rax"
        : "+a"(target)
        :
        : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
    check(exception_expected_hit(&error_code, &cr2), "a call into kernel data faults");
    check(cr2 == (uint64_t)return_instruction && (error_code & PF_INSTRUCTION_FETCH) != 0,
        "the fault is an instruction fetch from the data");

    /* Nothing below NULL_GUARD_END and in the gap of the higher half */
    check(!vmm_translate(0, &physical, &flags, &large), "the null page is not mapped");
    expect_page_fault(0, false, 0, "a read of address 0 faults");
    expect_page_fault(NULL_GUARD_END - 8, false, 0, "a read near address 0 faults");

    /* Direct map: a frame of the allocator is reachable at its HHDM address */
    uint64_t frame = pmm_alloc_page();
    check(vmm_translate((uint64_t)phys_to_virt(frame) + 123, &physical, &flags, &large) && physical == frame + 123,
        "the direct map maps physical memory at the HHDM offset");
    check((flags & VMM_EXECUTE) == 0, "the direct map is not executable");
    pmm_free_page(frame);

    /* Commit and decommit of 4 KiB pages in the lower space of HandleGC */
    const uint64_t small_size = 16 * PAGE_SIZE;
    uint64_t free_before = pmm_free_page_count();
    for(int round = 0; round < 2; round++)
    {
        check(vmm_commit(HANDLEGC_LOWER_BASE, small_size, VMM_WRITE), "4 KiB pages can be committed");
        uint64_t *words = (uint64_t *)HANDLEGC_LOWER_BASE;
        for(uint64_t index = 0; index < small_size / sizeof(uint64_t); index++)
        {
            check(words[index] == 0, "committed memory is zeroed");
            words[index] = index;
        }
        for(uint64_t offset = 0; offset < small_size; offset += PAGE_SIZE)
        {
            check(vmm_translate(HANDLEGC_LOWER_BASE + offset, &physical, &flags, &large) && !large && flags == VMM_WRITE,
                "a committed page is a writable 4 KiB page");
        }
        vmm_decommit(HANDLEGC_LOWER_BASE, small_size);
        expect_page_fault(HANDLEGC_LOWER_BASE, false, 0, "a decommitted page faults");
        if(round == 0)
        {
            /* The page tables created by the first round stay */
            free_before = pmm_free_page_count();
        }
    }
    check(pmm_free_page_count() == free_before, "decommit returns every frame");

    /* 2 MiB pages, as the handle table will use them */
    check(vmm_commit_large(HANDLEGC_UPPER_BASE, 2 * LARGE_PAGE_SIZE, VMM_WRITE), "2 MiB pages can be committed");
    check(vmm_translate(HANDLEGC_UPPER_BASE + LARGE_PAGE_SIZE + 4096, &physical, &flags, &large) && large,
        "a committed 2 MiB page is mapped as one page");
    check(physical % LARGE_PAGE_SIZE == 4096, "the offset inside a 2 MiB page is kept");
    volatile uint8_t *last = (volatile uint8_t *)(HANDLEGC_UPPER_BASE + 2 * LARGE_PAGE_SIZE - 1);
    check(*last == 0, "a committed 2 MiB page is zeroed");
    *last = 0xAB;
    check(*last == 0xAB, "a committed 2 MiB page is writable");
    vmm_decommit(HANDLEGC_UPPER_BASE, 2 * LARGE_PAGE_SIZE);
    check(!vmm_translate(HANDLEGC_UPPER_BASE, &physical, &flags, &large), "a decommitted 2 MiB page is not mapped");

    /* The boot continues on a kernel stack with a guard page */
    uint64_t rsp;
    __asm__ volatile("movq %%rsp, %0" : "=r"(rsp));
    check(kernel_stack_contains(rsp), "the kernel runs on a kernel stack");

    kprintf("Self-test: virtual memory ok (permissions, null page, direct map, 4 KiB and 2 MiB commit)\n");
}

static void check_format(const char *expected, const char *text, ...)
{
    char buffer[96];
    va_list arguments;
    va_start(arguments, text);
    size_t length = kvsnprintf(buffer, sizeof(buffer), text, arguments);
    va_end(arguments);
    if(strcmp(buffer, expected) != 0 || length != strlen(expected))
    {
        panic("self-test failed: \"%s\" formatted \"%s\", expected \"%s\"", text, buffer, expected);
    }
}

void selftest_kheap(void)
{
    /* Formatting into a buffer */
    check_format("[  42][42  ][-0042]", "[%4d][%-4d][%05d]", 42, 42, -42);
    check_format("0xff 0X00FF ff", "%#x %#06X %x", 255u, 255u, 255u);
    check_format("-9223372036854775808 18446744073709551615", "%ld %lu", INT64_MIN, UINT64_MAX);
    check_format("[abc][ ab][xy  ]", "[%s][%3.2s][%-4s]", "abc", "abc", "xy");
    check_format("[   7]", "[%*d]", 4, 7);
    check_format("0xffffffff80000000", "%p", (void *)0xffffffff80000000);
    char small[4];
    check(ksnprintf(small, sizeof(small), "%s", "overflow") == 8 && strcmp(small, "ove") == 0,
        "ksnprintf cuts and reports the full length");

    uint64_t free_before = pmm_free_page_count();

    /* Small objects: every class, aligned, distinct and usable */
    enum { COUNT = 600 };
    static uint8_t *objects[COUNT];
    for(int index = 0; index < COUNT; index++)
    {
        size_t size = 1 + (size_t)(index * 37) % KHEAP_LARGEST_SMALL;
        objects[index] = kmalloc(size);
        check(objects[index] != NULL, "kmalloc gives memory");
        check((uint64_t)objects[index] % 16 == 0, "kmalloc aligns to 16 bytes");
        check(kmalloc_usable_size(objects[index]) >= size, "the size class holds the request");
        memset(objects[index], (uint8_t)index, size);
    }
    for(int index = 0; index < COUNT; index++)
    {
        size_t size = 1 + (size_t)(index * 37) % KHEAP_LARGEST_SMALL;
        for(size_t offset = 0; offset < size; offset++)
        {
            check(objects[index][offset] == (uint8_t)index, "objects do not overlap");
        }
    }
    /* Free every other one, then refill: the freed slots come back */
    for(int index = 0; index < COUNT; index += 2)
    {
        kfree(objects[index]);
    }
    uint8_t *object = kmalloc(16);
    check(object[8] == KHEAP_POISON, "a freed object is poisoned");
    kfree(object);
    for(int index = 0; index < COUNT; index += 2)
    {
        objects[index] = kzalloc(48);
        check(objects[index][47] == 0, "kzalloc zeroes");
    }
    for(int index = 0; index < COUNT; index++)
    {
        kfree(objects[index]);
    }

    /* Large objects: whole pages with a guard page after them */
    uint8_t *large = kmalloc(3 * PAGE_SIZE);
    check(large != NULL && (uint64_t)large % 16 == 0, "large kmalloc gives aligned memory");
    check(kmalloc_usable_size(large) >= 3 * PAGE_SIZE, "a large allocation holds the request");
    large[3 * PAGE_SIZE - 1] = 1;
    uint64_t guard = align_up((uint64_t)large + kmalloc_usable_size(large), PAGE_SIZE);
    uint64_t physical;
    unsigned flags;
    bool is_large;
    check(!vmm_translate(guard, &physical, &flags, &is_large), "a guard page follows a large allocation");
    kfree(large);
    check(!vmm_translate((uint64_t)large, &physical, &flags, &is_large), "a freed large allocation is unmapped");
    check(kmalloc(0) == NULL, "kmalloc(0) gives nothing");
    kfree(NULL);

    /*
     * Each cache keeps at most one empty slab: the rest goes back. The page tables created for the large allocation
     * (page directory pointer table, page directory, page table) stay too
     */
    check(free_before - pmm_free_page_count() <= 7 + 3, "freed slabs return to the frame allocator");

    kprintf("Self-test: kernel heap ok (slab classes 16-%d B, large allocations, ksnprintf)\n", KHEAP_LARGEST_SMALL);
}

void selftest_time(void)
{
    check(interrupts_enabled(), "interrupts are enabled");

    uint64_t previous = time_now_ns();
    for(int index = 0; index < 10000; index++)
    {
        uint64_t now = time_now_ns();
        check(now >= previous, "time never goes back");
        previous = now;
    }

    /* The tick and the TSC agree: both were calibrated against the PIT */
    enum { SLEEP_MS = 50 };
    uint64_t ticks_before = time_ticks();
    uint64_t start = time_now_ns();
    time_sleep_ns(SLEEP_MS * 1000000ull);
    uint64_t elapsed_ms = (time_now_ns() - start) / 1000000;
    uint64_t ticks = time_ticks() - ticks_before;
    check(elapsed_ms >= SLEEP_MS, "sleep waits at least the time asked");
    check(elapsed_ms < SLEEP_MS * 10, "sleep does not wait much longer");
    check(ticks >= elapsed_ms / 2 && ticks <= elapsed_ms * 2 + 2, "the timer ticks at its rate");

    /* A short sleep spins and is precise */
    start = time_now_ns();
    time_sleep_ns(20000);
    check(time_now_ns() - start >= 20000, "a short sleep waits too");

    kprintf("Self-test: time ok (sleep of %d ms took %lu ms by the TSC, %lu ticks)\n", SLEEP_MS, elapsed_ms, ticks);
}

static uint64_t call_hits[MAX_CPUS];
static uint64_t read_results[MAX_CPUS];

static void count_call(void *argument)
{
    __atomic_add_fetch(&call_hits[cpu_current()->index], (uint64_t)argument, __ATOMIC_RELAXED);
}

static void read_word(void *address)
{
    read_results[cpu_current()->index] = *(volatile uint64_t *)address;
}

void selftest_smp(void)
{
    uint32_t count = cpu_count();
    check(cpu_current() == cpu_get(0) && cpu_current()->index == 0, "the boot CPU is CPU 0");
    for(uint32_t first = 0; first < count; first++)
    {
        check(cpu_get(first)->online && cpu_get(first)->index == first, "every CPU is online");
        for(uint32_t second = first + 1; second < count; second++)
        {
            check(cpu_get(first)->apic_id != cpu_get(second)->apic_id, "APIC ids differ");
        }
    }

    /* Calls reach every other CPU exactly once per call */
    smp_call_others(count_call, (void *)1);
    smp_call_others(count_call, (void *)2);
    for(uint32_t index = 1; index < count; index++)
    {
        check(call_hits[index] == 3, "a call runs once on every other CPU");
    }
    check(call_hits[0] == 0, "a call does not run on the caller");

    /* Every CPU has its own tick */
    uint64_t before[MAX_CPUS];
    for(uint32_t index = 0; index < count; index++)
    {
        before[index] = __atomic_load_n(&cpu_get(index)->ticks, __ATOMIC_ACQUIRE);
    }
    time_sleep_ns(20 * 1000000ull);
    for(uint32_t index = 0; index < count; index++)
    {
        check(__atomic_load_n(&cpu_get(index)->ticks, __ATOMIC_ACQUIRE) > before[index], "every CPU ticks");
    }

    /*
     * TLB shootdown: the other CPUs cache a translation, the page moves to another frame, and they must read the new
     * frame. Without the shootdown they would still read the old one
     */
    uint64_t address = HANDLEGC_LOWER_BASE;
    uint64_t old_frame = pmm_alloc_page();
    uint64_t new_frame = pmm_alloc_page();
    *(uint64_t *)phys_to_virt(old_frame) = 0x01D;
    *(uint64_t *)phys_to_virt(new_frame) = 0x2E3;
    vmm_map_page(address, old_frame, VMM_WRITE);
    smp_call_others(read_word, (void *)address);
    for(uint32_t index = 1; index < count; index++)
    {
        check(read_results[index] == 0x01D, "other CPUs read the mapped frame");
    }
    check(vmm_unmap_page(address) == old_frame, "unmap returns the frame");
    vmm_map_page(address, new_frame, VMM_WRITE);
    smp_call_others(read_word, (void *)address);
    for(uint32_t index = 1; index < count; index++)
    {
        check(read_results[index] == 0x2E3, "after the shootdown other CPUs read the new frame");
    }
    vmm_unmap_page(address);
    pmm_free_page(old_frame);
    pmm_free_page(new_frame);

    kprintf("Self-test: SMP ok (%u CPU(s): calls, ticks, TLB shootdown)\n", count);
}

enum { SCHED_THREADS = 8 };

static uint32_t ran_on[SCHED_THREADS];
static volatile bool stop_spinning;
static volatile uint64_t spin_counters[2];

static void record_cpu(void *argument)
{
    ran_on[(uint64_t)argument] = cpu_current()->index;
}

static void spin(void *argument)
{
    volatile uint64_t *counter = argument;
    while(!stop_spinning)
    {
        (*counter)++;
    }
}

static uint64_t worst_wake_latency;

/* High priority: sleeps and measures how late it wakes, while a normal thread spins on the same CPU */
static void wake_latency(void *argument)
{
    (void)argument;
    for(int round = 0; round < 10; round++)
    {
        uint64_t deadline = time_now_ns() + 2000000;
        thread_sleep_ns(2000000);
        uint64_t late = time_now_ns() - deadline;
        if(late > worst_wake_latency)
        {
            worst_wake_latency = late;
        }
    }
}

static bool access_was_preempted;

/* Spins 10 ms (two quanta) inside an object access while another thread is ready on the same CPU */
static void long_access(void *argument)
{
    volatile uint64_t *other = argument;
    object_access_begin();
    uint64_t before = *other;
    uint64_t end = time_now_ns() + 10000000;
    while(time_now_ns() < end)
    {
        cpu_pause();
    }
    access_was_preempted = *other != before;
    object_access_end();
}

/* Safepoint scenario */
static volatile bool mutators_stop;
static volatile bool access_go;
static volatile bool access_inside;
static volatile bool access_finished;

static void polling_mutator(void *argument)
{
    (void)argument;
    while(!mutators_stop)
    {
        safepoint_poll();
        cpu_pause();
    }
}

static void sleeping_mutator(void *argument)
{
    (void)argument;
    thread_sleep_ns(200000000);
}

static void accessing_mutator(void *argument)
{
    (void)argument;
    while(!access_go)
    {
        safepoint_poll();
        cpu_pause();
    }
    object_access_begin();
    access_inside = true;
    uint64_t end = time_now_ns() + 20000000;
    while(time_now_ns() < end)
    {
        cpu_pause();
    }
    access_finished = true;
    object_access_end();
    while(!mutators_stop)
    {
        safepoint_poll();
        cpu_pause();
    }
}

static uint64_t safepoint_idle_wait_ns;
static uint64_t safepoint_access_wait_ns;
static bool safepoint_saw_finished;

static void gc_thread(void *argument)
{
    (void)argument;
    /* The sleeping mutator is not running: the GC must not wait for it */
    thread_sleep_ns(5000000);
    uint64_t start = time_now_ns();
    safepoint_wait(safepoint_epoch_advance());
    safepoint_idle_wait_ns = time_now_ns() - start;

    /* A mutator inside an object access is never preempted, so the GC waits for the end of the access */
    access_go = true;
    while(!access_inside)
    {
        thread_sleep_ns(1000000);
    }
    start = time_now_ns();
    safepoint_wait(safepoint_epoch_advance());
    safepoint_access_wait_ns = time_now_ns() - start;
    safepoint_saw_finished = access_finished;
}

void selftest_sched(void)
{
    uint32_t count = cpu_count();
    uint32_t other = count > 1 ? 1 : 0;

    /* Threads on every CPU */
    struct thread *threads[SCHED_THREADS];
    for(uint64_t index = 0; index < SCHED_THREADS; index++)
    {
        threads[index] = thread_create("record", record_cpu, (void *)index, THREAD_PRIORITY_NORMAL,
            (uint32_t)(index % count), 0);
    }
    for(int index = 0; index < SCHED_THREADS; index++)
    {
        thread_join(threads[index]);
        check(ran_on[index] == index % count, "a thread runs on its CPU");
    }

    /* The timer preempts: two threads that never yield both run on one CPU */
    stop_spinning = false;
    struct thread *first = thread_create("spin", spin, (void *)&spin_counters[0], THREAD_PRIORITY_NORMAL, other, 0);
    struct thread *second = thread_create("spin", spin, (void *)&spin_counters[1], THREAD_PRIORITY_NORMAL, other, 0);
    uint64_t start = time_now_ns();
    thread_sleep_ns(30000000);
    check(time_now_ns() - start >= 30000000, "thread_sleep_ns sleeps at least the time");
    uint64_t counts[2] = { spin_counters[0], spin_counters[1] };
    check(counts[0] > 0 && counts[1] > 0, "the timer preempts a thread that never yields");

    /* A high-priority thread preempts a spinning normal one as soon as it wakes */
    struct thread *latency = thread_create("latency", wake_latency, NULL, THREAD_PRIORITY_HIGH, other, 0);
    thread_join(latency);
    check(worst_wake_latency < 3000000, "a high-priority thread wakes within a tick");

    /* No preemption inside an object access: the other spinner stands still for two quanta */
    struct thread *access = thread_create("access", long_access, (void *)&spin_counters[0], THREAD_PRIORITY_NORMAL,
        other, 0);
    thread_join(access);
    check(!access_was_preempted, "an object access is not preempted");
    stop_spinning = true;
    thread_join(first);
    thread_join(second);

    /* Safepoints: mutators on different CPUs, the GC thread with high priority */
    uint32_t polling_cpu = 1 % count;
    uint32_t access_cpu = 2 % count;
    struct thread *mutators[3] =
    {
        thread_create("poll", polling_mutator, NULL, THREAD_PRIORITY_NORMAL, polling_cpu, THREAD_MUTATOR),
        thread_create("sleep", sleeping_mutator, NULL, THREAD_PRIORITY_NORMAL, polling_cpu, THREAD_MUTATOR),
        thread_create("access", accessing_mutator, NULL, THREAD_PRIORITY_NORMAL, access_cpu, THREAD_MUTATOR),
    };
    struct thread *gc = thread_create("gc", gc_thread, NULL, THREAD_PRIORITY_HIGH, 3 % count, 0);
    thread_join(gc);
    mutators_stop = true;
    for(int index = 0; index < 3; index++)
    {
        thread_join(mutators[index]);
    }
    check(safepoint_idle_wait_ns < 2000000, "the GC does not wait for a sleeping mutator");
    check(safepoint_saw_finished, "the GC waits for the end of an object access");

    uint64_t switches = 0;
    for(uint32_t index = 0; index < count; index++)
    {
        switches += cpu_get(index)->context_switches;
    }
    kprintf("Self-test: scheduler ok (preemption, sleep, wake of a high priority %lu us late, safepoint wait %lu us "
        "idle / %lu us behind an object access; %lu switches)\n", worst_wake_latency / 1000,
        safepoint_idle_wait_ns / 1000, safepoint_access_wait_ns / 1000, switches);
}

/* Recursion that the compiler cannot turn into a loop: every frame keeps a buffer alive */
__attribute__((noinline)) static uint64_t overflow_stack(uint64_t depth)
{
    volatile uint8_t buffer[512];
    buffer[0] = (uint8_t)depth;
    if(depth == UINT64_MAX)
    {
        return 0;
    }
    return overflow_stack(depth + 1) + buffer[0];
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
        case 4:
            kprintf("Crash test: overflow of the kernel stack\n");
            overflow_stack(0);
            break;
        case 5:
        {
            kprintf("Crash test: double free in the kernel heap\n");
            void *object = kmalloc(64);
            kfree(object);
            kfree(object);
            break;
        }
        case 6:
            kprintf("Crash test: an interrupt without a handler\n");
            __asm__ volatile("int $0x41");
            break;
        case 7:
        {
            kprintf("Crash test: yield while a spinlock is held\n");
            static struct spinlock held = SPINLOCK_INIT;
            spinlock_lock(&held);
            thread_yield();
            break;
        }
        default:
            panic("unknown crash test %d", kind);
    }
}
