#include <stdint.h>

#include <plurality/print.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/gdt.h>
#include <plurality/x86_64/interrupts.h>

struct __attribute__((packed)) idt_entry
{
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

_Static_assert(sizeof(struct idt_entry) == 16, "IDT entry layout");

enum
{
    STUB_SIZE = 16,

    /* Present, ring 0, 64-bit interrupt gate: the CPU clears IF on entry */
    GATE_INTERRUPT = 0x8E,
};

extern const uint8_t interrupt_stubs[];
extern const uint8_t interrupt_stubs_end[];

static struct idt_entry idt[VECTOR_COUNT];

static void set_gate(int vector, uint8_t ist)
{
    uint64_t handler = (uint64_t)&interrupt_stubs[vector * STUB_SIZE];
    idt[vector] = (struct idt_entry)
    {
        .offset_low = handler & 0xFFFF,
        .selector = GDT_KERNEL_CODE,
        .ist = ist,
        .type_attributes = GATE_INTERRUPT,
        .offset_middle = (handler >> 16) & 0xFFFF,
        .offset_high = handler >> 32,
        .reserved = 0,
    };
}

void idt_init(void)
{
    if(interrupt_stubs_end - interrupt_stubs != VECTOR_COUNT * STUB_SIZE)
    {
        panic("Interrupt stubs take %ld bytes instead of %d", (long)(interrupt_stubs_end - interrupt_stubs),
            VECTOR_COUNT * STUB_SIZE);
    }
    for(int vector = 0; vector < VECTOR_COUNT; vector++)
    {
        set_gate(vector, 0);
    }
    set_gate(VECTOR_DOUBLE_FAULT, IST_DOUBLE_FAULT);
    set_gate(VECTOR_NMI, IST_NMI);
    set_gate(VECTOR_MACHINE_CHECK, IST_MACHINE_CHECK);
    idt_load();
}

void idt_load(void)
{
    struct descriptor_table_register idtr = { .limit = sizeof(idt) - 1, .base = (uint64_t)idt };
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");
}
