#include <stddef.h>
#include <stdint.h>

#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/gdt.h>

/* 64-bit task state segment: only the stack pointers matter in long mode */
struct __attribute__((packed)) tss
{
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t io_map_base;
};

_Static_assert(sizeof(struct tss) == 104, "TSS layout");

enum
{
    IST_STACK_SIZE = 16 * 1024,
    IST_STACK_COUNT = 3,
    TSS_TYPE_AVAILABLE = 0x89,  /* present, 64-bit TSS, available */
};

/* Access byte and flags of the code and data descriptors; base and limit are ignored in long mode */
#define DESCRIPTOR_KERNEL_CODE 0x00AF9A000000FFFFull    /* present, ring 0, code, readable; L (64-bit) */
#define DESCRIPTOR_KERNEL_DATA 0x00CF92000000FFFFull    /* present, ring 0, data, writable */
#define DESCRIPTOR_USER_DATA 0x00CFF2000000FFFFull      /* present, ring 3, data, writable */
#define DESCRIPTOR_USER_CODE 0x00AFFA000000FFFFull      /* present, ring 3, code, readable; L */

/* One CPU for now: per-CPU GDT and TSS come with the other CPUs (stage 6) */
static struct tss tss;
static uint64_t gdt[7];
static _Alignas(16) uint8_t ist_stacks[IST_STACK_COUNT][IST_STACK_SIZE];

/* A TSS descriptor takes two GDT slots: the base address does not fit in one */
static void set_tss_descriptor(uint64_t *slot, const struct tss *segment)
{
    uint64_t base = (uint64_t)segment;
    uint64_t limit = sizeof(*segment) - 1;
    slot[0] = (limit & 0xFFFF)
        | ((base & 0xFFFFFF) << 16)
        | ((uint64_t)TSS_TYPE_AVAILABLE << 40)
        | (((limit >> 16) & 0xF) << 48)
        | (((base >> 24) & 0xFF) << 56);
    slot[1] = base >> 32;
}

void gdt_init(void)
{
    for(int index = 0; index < IST_STACK_COUNT; index++)
    {
        /* Stacks grow down: the slot holds the end of the stack */
        tss.ist[index] = (uint64_t)&ist_stacks[index][IST_STACK_SIZE];
    }
    /* No I/O permission bitmap: the base points past the segment limit */
    tss.io_map_base = sizeof(tss);

    gdt[0] = 0;
    gdt[GDT_KERNEL_CODE / 8] = DESCRIPTOR_KERNEL_CODE;
    gdt[GDT_KERNEL_DATA / 8] = DESCRIPTOR_KERNEL_DATA;
    gdt[GDT_USER_DATA / 8] = DESCRIPTOR_USER_DATA;
    gdt[GDT_USER_CODE / 8] = DESCRIPTOR_USER_CODE;
    set_tss_descriptor(&gdt[GDT_TSS / 8], &tss);

    struct descriptor_table_register gdtr = { .limit = sizeof(gdt) - 1, .base = (uint64_t)gdt };
    __asm__ volatile(
        "lgdt %0\n"
        /* CS can be reloaded only by a far jump or return */
        "pushq %1\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw %w2, %%ds\n"
        "movw %w2, %%es\n"
        "movw %w2, %%ss\n"
        "xorl %%eax, %%eax\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        "ltr %w3\n"
        :
        : "m"(gdtr), "i"((uint64_t)GDT_KERNEL_CODE), "r"((uint64_t)GDT_KERNEL_DATA), "r"((uint64_t)GDT_TSS)
        : "rax", "memory");
}
