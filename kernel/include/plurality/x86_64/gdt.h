#pragma once

#include <stdint.h>

/*
 * Segment selectors. User data comes before user code: the order sysret expects
 * (it loads SS from STAR + 8 and CS from STAR + 16)
 */
enum
{
    GDT_KERNEL_CODE = 0x08,
    GDT_KERNEL_DATA = 0x10,
    GDT_USER_DATA = 0x18 | 3,
    GDT_USER_CODE = 0x20 | 3,
    GDT_TSS = 0x28,
};

/*
 * Interrupt stack table slots of the TSS (1-based, as in the IDT entry). A fault on these vectors switches to a stack
 * of its own: a double fault after a stack overflow must not fault again on the same stack
 */
enum
{
    IST_DOUBLE_FAULT = 1,
    IST_NMI = 2,
    IST_MACHINE_CHECK = 3,
};

enum
{
    IST_STACK_COUNT = 3,
    IST_STACK_SIZE = 16 * 1024,
    GDT_ENTRY_COUNT = 7,
};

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

/* Every CPU has its own GDT and TSS: a busy TSS cannot be loaded by a second CPU */
struct gdt_cpu
{
    uint64_t gdt[GDT_ENTRY_COUNT];
    struct tss tss;
};

/* Loads the GDT and the TSS of the calling CPU, with the given IST stack tops, and reloads the segment registers */
void gdt_init(struct gdt_cpu *cpu, const uint64_t ist_tops[IST_STACK_COUNT]);

/* gdt_init for the boot CPU, with static IST stacks (it runs before the kernel heap exists) */
void gdt_init_boot(struct gdt_cpu *cpu);
