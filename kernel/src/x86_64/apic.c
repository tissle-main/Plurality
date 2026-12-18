#include <stdbool.h>
#include <stdint.h>

#include <plurality/io.h>
#include <plurality/print.h>
#include <plurality/vmm.h>
#include <plurality/x86_64/apic.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

/* Ports of the two 8259 PICs */
enum
{
    PIC_MASTER_COMMAND = 0x20,
    PIC_MASTER_DATA = 0x21,
    PIC_SLAVE_COMMAND = 0xA0,
    PIC_SLAVE_DATA = 0xA1,
    PIC_EOI = 0x20,
};

/* Registers of the local APIC, as offsets in its MMIO page */
enum
{
    APIC_ID = 0x020,
    APIC_VERSION = 0x030,
    APIC_TASK_PRIORITY = 0x080,
    APIC_EOI = 0x0B0,
    APIC_SPURIOUS = 0x0F0,
    APIC_ERROR_STATUS = 0x280,
    APIC_COMMAND_LOW = 0x300,
    APIC_COMMAND_HIGH = 0x310,
    APIC_LVT_TIMER = 0x320,
    APIC_LVT_LINT0 = 0x350,
    APIC_LVT_ERROR = 0x370,
    APIC_TIMER_INITIAL = 0x380,
    APIC_TIMER_CURRENT = 0x390,
    APIC_TIMER_DIVIDE = 0x3E0,
};

#define APIC_BASE_ENABLE ((uint64_t)1 << 11)
#define APIC_BASE_X2APIC ((uint64_t)1 << 10)
#define APIC_BASE_ADDRESS ((uint64_t)0x000FFFFFFFFFF000)
#define APIC_SOFTWARE_ENABLE (1u << 8)
#define APIC_LVT_MASKED (1u << 16)
#define APIC_LVT_PERIODIC (1u << 17)
#define APIC_DIVIDE_BY_16 0x3u
#define APIC_COMMAND_PENDING (1u << 12)
#define APIC_COMMAND_ASSERT (1u << 14)

static volatile uint32_t *registers;

static uint32_t read_register(unsigned offset)
{
    return registers[offset / 4];
}

static void write_register(unsigned offset, uint32_t value)
{
    registers[offset / 4] = value;
}

/*
 * The PIC delivers on vectors 8-15 after reset, the same as the exceptions. Remap it to VECTOR_PIC_BASE first, so a
 * stray interrupt is never taken for a double fault, then mask every line
 */
static void pic_disable(void)
{
    outb(PIC_MASTER_COMMAND, 0x11);         /* ICW1: initialize, ICW4 follows */
    outb(PIC_SLAVE_COMMAND, 0x11);
    outb(PIC_MASTER_DATA, VECTOR_PIC_BASE);         /* ICW2: vector base */
    outb(PIC_SLAVE_DATA, VECTOR_PIC_BASE + 8);
    outb(PIC_MASTER_DATA, 0x04);            /* ICW3: slave on line 2 */
    outb(PIC_SLAVE_DATA, 0x02);
    outb(PIC_MASTER_DATA, 0x01);            /* ICW4: 8086 mode */
    outb(PIC_SLAVE_DATA, 0x01);
    outb(PIC_MASTER_DATA, 0xFF);
    outb(PIC_SLAVE_DATA, 0xFF);
}

/* A masked PIC can still signal IRQ 7 or 15 as spurious: no EOI for its own line, but the slave's goes via the master */
static void pic_spurious(struct interrupt_frame *frame)
{
    if(frame->vector == VECTOR_PIC_BASE + 15)
    {
        outb(PIC_MASTER_COMMAND, PIC_EOI);
    }
}

/* A spurious interrupt of the local APIC needs no EOI */
static void apic_spurious(struct interrupt_frame *frame)
{
    (void)frame;
}

static void apic_error(struct interrupt_frame *frame)
{
    (void)frame;
    write_register(APIC_ERROR_STATUS, 0);
    uint32_t status = read_register(APIC_ERROR_STATUS);
    panic("local APIC error, status %x", status);
}

void apic_init(void)
{
    /* The PIC and the handlers are shared: the boot CPU sets them up, the others only enable their own APIC */
    bool first = registers == NULL;
    if(first)
    {
        pic_disable();
        interrupt_register(VECTOR_PIC_BASE + 7, pic_spurious);
        interrupt_register(VECTOR_PIC_BASE + 15, pic_spurious);
        interrupt_register(VECTOR_APIC_SPURIOUS, apic_spurious);
        interrupt_register(VECTOR_APIC_ERROR, apic_error);
    }

    if((cpuid(1, 0).edx & (1u << 9)) == 0)
    {
        panic("apic: the CPU has no local APIC");
    }
    uint64_t base = read_msr(MSR_APIC_BASE);
    if((base & APIC_BASE_X2APIC) != 0)
    {
        panic("apic: the local APIC is in x2APIC mode; only xAPIC is supported yet");
    }
    if((base & APIC_BASE_ENABLE) == 0)
    {
        write_msr(MSR_APIC_BASE, base | APIC_BASE_ENABLE);
    }
    if(first)
    {
        /* Every CPU sees its own local APIC at the same physical address */
        registers = vmm_map_mmio(base & APIC_BASE_ADDRESS, 4096);
    }

    /* Accept every priority, no legacy interrupts through LINT0 (the PIC), errors on their own vector */
    write_register(APIC_TASK_PRIORITY, 0);
    write_register(APIC_LVT_LINT0, APIC_LVT_MASKED);
    write_register(APIC_LVT_TIMER, APIC_LVT_MASKED);
    write_register(APIC_LVT_ERROR, VECTOR_APIC_ERROR);
    write_register(APIC_ERROR_STATUS, 0);
    write_register(APIC_ERROR_STATUS, 0);
    write_register(APIC_SPURIOUS, APIC_SOFTWARE_ENABLE | VECTOR_APIC_SPURIOUS);
    write_register(APIC_EOI, 0);

    if(first)
    {
        kprintf("Local APIC: id %u, version %x, registers at %016lx\n", apic_id(),
            read_register(APIC_VERSION) & 0xFF, base & APIC_BASE_ADDRESS);
    }
}

void apic_send_ipi(uint32_t destination, uint8_t vector)
{
    /* Interrupts off: a handler on this CPU must not start its own command between the two writes */
    bool enabled = interrupts_enabled();
    interrupts_disable();
    while((read_register(APIC_COMMAND_LOW) & APIC_COMMAND_PENDING) != 0)
    {
        cpu_pause();
    }
    write_register(APIC_COMMAND_HIGH, destination << 24);
    /*
     * No wait for the delivery after the write (as in Linux): the next command waits before its own write. Under a
     * hypervisor every access to the APIC is an exit, so a send costs as many exits as it makes accesses
     */
    write_register(APIC_COMMAND_LOW, APIC_COMMAND_ASSERT | vector);
    if(enabled)
    {
        interrupts_enable();
    }
}

void apic_eoi(void)
{
    write_register(APIC_EOI, 0);
}

uint32_t apic_id(void)
{
    return read_register(APIC_ID) >> 24;
}

void apic_timer_set(uint32_t initial_count, bool periodic, bool masked)
{
    write_register(APIC_TIMER_DIVIDE, APIC_DIVIDE_BY_16);
    write_register(APIC_LVT_TIMER,
        VECTOR_TIMER | (periodic ? APIC_LVT_PERIODIC : 0) | (masked ? APIC_LVT_MASKED : 0));
    /* Writing the initial count starts the timer */
    write_register(APIC_TIMER_INITIAL, initial_count);
}

uint32_t apic_timer_current(void)
{
    return read_register(APIC_TIMER_CURRENT);
}
