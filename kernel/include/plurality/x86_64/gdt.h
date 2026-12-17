#pragma once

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

/* Loads the GDT and the TSS of the calling CPU and reloads the segment registers */
void gdt_init(void);
