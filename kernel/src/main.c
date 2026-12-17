#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/io.h>
#include <plurality/memory.h>
#include <plurality/pmm.h>
#include <plurality/print.h>
#include <plurality/selftest.h>
#include <plurality/serial.h>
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

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

/* Base revision the kernel was loaded with, or 0 if Limine supports none that the kernel accepts */
uint64_t hhdm_offset;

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

/* Entry point: Limine jumps here in long mode, on its own stack, with the requests answered */
void kmain(void)
{
    serial_init();
    kprintf("\nPlurality: kernel started\n");

    /* First, so that any fault below prints a dump instead of a triple fault and a reboot */
    gdt_init();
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
    kprintf("Physical memory: %lu MiB free of %lu MiB managed\n",
        pmm_free_page_count() * PAGE_SIZE / (1024 * 1024), pmm_managed_page_count() * PAGE_SIZE / (1024 * 1024));
    selftest_pmm();

#ifdef PLURALITY_CRASH_TEST
    /* After every part a crash test may use */
    selftest_crash(PLURALITY_CRASH_TEST);
#endif

    kprintf("Plurality: boot complete\n");
    cpu_halt_forever();
}
