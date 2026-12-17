#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/io.h>
#include <plurality/kstack.h>
#include <plurality/measure.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/sched.h>
#include <plurality/selftest.h>
#include <plurality/serial.h>
#include <plurality/smp.h>
#include <plurality/time.h>
#include <plurality/vmm.h>
#include <plurality/x86_64/apic.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/gdt.h>
#include <plurality/x86_64/interrupts.h>

/*
 * Requests to Limine. The bootloader finds them between the start and end markers and fills the responses
 * before it jumps to kmain. "volatile": the compiler must not assume the responses stay NULL.
 * The base revision is the newest this kernel knows; an older Limine loads it with the newest revision it supports
 */
enum { REQUESTED_BASE_REVISION = 6, MINIMAL_BASE_REVISION = 3 };

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(REQUESTED_BASE_REVISION);

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request =
{
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request =
{
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_bootloader_info_request bootloader_info_request =
{
    .id = LIMINE_BOOTLOADER_INFO_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request executable_address_request =
{
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request mp_request =
{
    .id = LIMINE_MP_REQUEST_ID,
    .revision = 0,
    .flags = 0,     /* xAPIC: no x2APIC unless the firmware already uses it */
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

uint64_t hhdm_offset;

/*
 * The memory map, copied before the bootloader memory that holds Limine's copy is reclaimed.
 * A Limine map has a few dozen entries
 */
enum { MAX_MEMMAP_ENTRIES = 256 };
static struct limine_memmap_entry memmap_copy[MAX_MEMMAP_ENTRIES];
static uint64_t memmap_copy_count;

/* Base revision the kernel was loaded with, or 0 if Limine supports none that the kernel accepts */
static uint64_t loaded_base_revision(void)
{
    if(LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision))
    {
        return LIMINE_LOADED_BASE_REVISION_VALID(limine_base_revision)
            ? LIMINE_LOADED_BASE_REVISION(limine_base_revision) : REQUESTED_BASE_REVISION;
    }
    if(LIMINE_LOADED_BASE_REVISION_VALID(limine_base_revision))
    {
        return LIMINE_LOADED_BASE_REVISION(limine_base_revision);
    }
    return 0;
}

static const char *memmap_type_name(uint64_t type)
{
    switch(type)
    {
        case LIMINE_MEMMAP_USABLE: return "usable";
        case LIMINE_MEMMAP_RESERVED: return "reserved";
        case LIMINE_MEMMAP_ACPI_RECLAIMABLE: return "ACPI reclaimable";
        case LIMINE_MEMMAP_ACPI_NVS: return "ACPI NVS";
        case LIMINE_MEMMAP_BAD_MEMORY: return "bad memory";
        case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "bootloader reclaimable";
        case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return "kernel and modules";
        case LIMINE_MEMMAP_FRAMEBUFFER: return "framebuffer";
        case LIMINE_MEMMAP_RESERVED_MAPPED: return "reserved, mapped";
        default: return "unknown";
    }
}

static void print_memory_map(void)
{
    struct limine_memmap_response *response = memmap_request.response;
    if(response == NULL)
    {
        panic("Limine gave no memory map");
    }

    uint64_t usable = 0;
    kprintf("Memory map, %lu entries:\n", response->entry_count);
    for(uint64_t index = 0; index < response->entry_count; index++)
    {
        struct limine_memmap_entry *entry = response->entries[index];
        kprintf("  %016lx-%016lx %10lu KiB  %s\n", entry->base, entry->base + entry->length, entry->length / 1024,
            memmap_type_name(entry->type));
        if(entry->type == LIMINE_MEMMAP_USABLE)
        {
            usable += entry->length;
        }
    }
    kprintf("Usable memory: %lu MiB\n", usable / (1024 * 1024));
}

static void copy_memory_map(const struct limine_memmap_response *response)
{
    if(response->entry_count > MAX_MEMMAP_ENTRIES)
    {
        panic("the memory map has %lu entries, more than %d", response->entry_count, MAX_MEMMAP_ENTRIES);
    }
    for(uint64_t index = 0; index < response->entry_count; index++)
    {
        memmap_copy[index] = *response->entries[index];
    }
    memmap_copy_count = response->entry_count;
}

static uint64_t to_mib(uint64_t pages)
{
    return pages * PAGE_SIZE / (1024 * 1024);
}

/*
 * Second half of the boot, on a kernel stack and the kernel's page tables. The other CPUs start first: they are parked
 * in bootloader memory. Then that memory is reclaimed, and nothing of the bootloader is used from there on
 */
__attribute__((noreturn)) static void kmain_on_kernel_stack(void)
{
    apic_init();
    time_init();
    sched_init_boot();
    interrupts_enable();
    smp_start(mp_request.response);

    uint64_t reclaimed = 0;
    for(uint64_t index = 0; index < memmap_copy_count; index++)
    {
        if(memmap_copy[index].type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE)
        {
            reclaimed += pmm_reclaim(memmap_copy[index].base, memmap_copy[index].length);
        }
    }
    kprintf("Bootloader memory reclaimed: %lu KiB; physical memory: %lu MiB free of %lu MiB managed\n",
        reclaimed * PAGE_SIZE / 1024, to_mib(pmm_free_page_count()), to_mib(pmm_managed_page_count()));

    selftest_pmm();
    selftest_vmm();
    selftest_kheap();
    selftest_time();
    selftest_smp();
    selftest_sched();
    selftest_handlegc();

#ifdef PLURALITY_CRASH_TEST
    /* After every part a crash test may use */
    selftest_crash(PLURALITY_CRASH_TEST);
#endif

#ifdef PLURALITY_MEASURE
    measure_all();
#endif

    kprintf("Plurality: boot complete\n");
    /* CPU 0 goes on with its idle thread and whatever threads it has */
    thread_exit();
}

/* Entry point: Limine jumps here in long mode, on its own stack, with the requests answered */
void kmain(void)
{
    serial_init();
    /* Before any lock: spinlocks count through the GS base */
    cpu_init_boot();
    kprintf("\nPlurality: kernel started\n");

    /* First, so that any fault below prints a dump instead of a triple fault and a reboot */
    idt_init();
    selftest_exceptions();

    uint64_t revision = loaded_base_revision();
    if(revision < MINIMAL_BASE_REVISION)
    {
        panic("Limine supports no base revision from %d to %d", MINIMAL_BASE_REVISION, REQUESTED_BASE_REVISION);
    }
    kprintf("Limine protocol base revision %lu\n", revision);
    if(bootloader_info_request.response != NULL)
    {
        kprintf("Bootloader: %s %s\n", bootloader_info_request.response->name, bootloader_info_request.response->version);
    }
    if(hhdm_request.response == NULL)
    {
        panic("Limine gave no higher half direct map");
    }
    hhdm_offset = hhdm_request.response->offset;
    kprintf("Higher half direct map at %p\n", (void *)hhdm_offset);

    print_memory_map();

    pmm_init(memmap_request.response);
    kprintf("Physical memory: %lu MiB free of %lu MiB managed\n", to_mib(pmm_free_page_count()),
        to_mib(pmm_managed_page_count()));

    if(executable_address_request.response == NULL)
    {
        panic("Limine gave no executable address");
    }
    copy_memory_map(memmap_request.response);
    vmm_init(memmap_request.response, executable_address_request.response);
    kprintf("Page tables: switched to the kernel's own (root %016lx)\n", vmm_root());

    uint64_t stack_top = kernel_stack_allocate();
    cpu_set_boot_stack(stack_top);
    switch_stack_and_call(stack_top, kmain_on_kernel_stack);
}
