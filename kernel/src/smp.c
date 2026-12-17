#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <limine.h>

#include <plurality/kheap.h>
#include <plurality/kstack.h>
#include <plurality/print.h>
#include <plurality/smp.h>
#include <plurality/spinlock.h>
#include <plurality/time.h>
#include <plurality/vmm.h>
#include <plurality/x86_64/apic.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/gdt.h>
#include <plurality/x86_64/interrupts.h>

#define MSR_GS_BASE 0xC0000101u
#define MSR_KERNEL_GS_BASE 0xC0000102u

enum
{
    TSC_SYNC_ROUNDS = 1000,
    AP_START_TIMEOUT_MS = 1000,
};

/* Read by the AP trampoline (smp.S) */
uint64_t smp_ap_page_table_root;
void smp_ap_trampoline(struct limine_mp_info *info);
__attribute__((noreturn)) void smp_ap_main(struct cpu *cpu);

static struct cpu boot_cpu;
static struct cpu *cpus[MAX_CPUS];
static uint32_t online_count;

static struct spinlock call_lock = SPINLOCK_INIT;
static void (*call_function)(void *argument);
static void *call_argument;
static uint32_t call_pending;

/* TSC check, one AP at a time: the turn passes between the boot CPU (0) and the AP (1) with a TSC value */
static uint64_t sync_value;
static uint32_t sync_turn;
static uint64_t tsc_skew;
static uint64_t tsc_skew_ap;      /* the AP side records here: the two sides run at once */

static void set_current(struct cpu *cpu)
{
    cpu->self = cpu;
    write_msr(MSR_GS_BASE, (uint64_t)cpu);
    write_msr(MSR_KERNEL_GS_BASE, 0);
}

void cpu_init_boot(void)
{
    gdt_init_boot(&boot_cpu.gdt);
    set_current(&boot_cpu);
    boot_cpu.index = 0;
    boot_cpu.online = true;
    cpus[0] = &boot_cpu;
    online_count = 1;
}

void cpu_set_boot_stack(uint64_t stack_top)
{
    boot_cpu.kernel_stack_top = stack_top;
}

uint32_t cpu_count(void)
{
    return __atomic_load_n(&online_count, __ATOMIC_ACQUIRE);
}

struct cpu *cpu_get(uint32_t index)
{
    return index < cpu_count() ? cpus[index] : NULL;
}

uint64_t smp_tsc_skew(void)
{
    return tsc_skew;
}

static void record_skew(uint64_t *skew, uint64_t ahead, uint64_t behind)
{
    if(behind < ahead && ahead - behind > *skew)
    {
        *skew = ahead - behind;
    }
}

static void wait_turn(uint32_t turn)
{
    uint64_t deadline = time_now_ns() + AP_START_TIMEOUT_MS * 1000000ull;
    while(__atomic_load_n(&sync_turn, __ATOMIC_ACQUIRE) != turn)
    {
        if(time_now_ns() > deadline)
        {
            panic("smp: no answer in the TSC check: the other CPU did not start");
        }
        cpu_pause();
    }
}

/*
 * Each side reads the TSC after it sees the other's value, so its own must not be smaller: a smaller one means its
 * TSC is behind by at least the difference
 */
static void tsc_sync_boot_side(void)
{
    for(int round = 0; round < TSC_SYNC_ROUNDS; round++)
    {
        wait_turn(0);
        if(round > 0)
        {
            record_skew(&tsc_skew, __atomic_load_n(&sync_value, __ATOMIC_RELAXED), read_tsc());
        }
        __atomic_store_n(&sync_value, read_tsc(), __ATOMIC_RELAXED);
        __atomic_store_n(&sync_turn, 1, __ATOMIC_RELEASE);
    }
    wait_turn(0);
    if(tsc_skew_ap > tsc_skew)
    {
        tsc_skew = tsc_skew_ap;
    }
}

static void tsc_sync_ap_side(void)
{
    for(int round = 0; round < TSC_SYNC_ROUNDS; round++)
    {
        wait_turn(1);
        record_skew(&tsc_skew_ap, __atomic_load_n(&sync_value, __ATOMIC_RELAXED), read_tsc());
        __atomic_store_n(&sync_value, read_tsc(), __ATOMIC_RELAXED);
        __atomic_store_n(&sync_turn, 0, __ATOMIC_RELEASE);
    }
}

static void call_interrupt(struct interrupt_frame *frame)
{
    (void)frame;
    call_function(call_argument);
    __atomic_sub_fetch(&call_pending, 1, __ATOMIC_RELEASE);
    apic_eoi();
}

void smp_call_others(void (*function)(void *argument), void *argument)
{
    uint32_t count = cpu_count();
    if(count == 1)
    {
        return;
    }
    if(!interrupts_enabled())
    {
        panic("smp_call_others with interrupts disabled: it could wait forever for another caller");
    }
    spinlock_lock(&call_lock);
    call_function = function;
    call_argument = argument;
    __atomic_store_n(&call_pending, count - 1, __ATOMIC_RELEASE);
    uint32_t self = cpu_current()->index;
    for(uint32_t index = 0; index < count; index++)
    {
        if(index != self)
        {
            apic_send_ipi(cpus[index]->apic_id, VECTOR_CALL);
        }
    }
    while(__atomic_load_n(&call_pending, __ATOMIC_ACQUIRE) != 0)
    {
        cpu_pause();
    }
    spinlock_unlock(&call_lock);
}

/* A started CPU, on the kernel's page tables and its own stack (smp.S) */
void smp_ap_main(struct cpu *cpu)
{
    /* The boot CPU allocated the IST stacks and left their tops in the TSS */
    uint64_t ist_tops[IST_STACK_COUNT];
    for(int index = 0; index < IST_STACK_COUNT; index++)
    {
        ist_tops[index] = cpu->gdt.tss.ist[index];
    }
    gdt_init(&cpu->gdt, ist_tops);
    idt_load();
    set_current(cpu);
    write_cr0(read_cr0() | CR0_WRITE_PROTECT);

    apic_init();
    if(apic_id() != cpu->apic_id)
    {
        panic("CPU %u: local APIC id %u, Limine reported %u", cpu->index, apic_id(), cpu->apic_id);
    }
    tsc_sync_ap_side();
    time_start_tick();

    __atomic_store_n(&cpu->online, true, __ATOMIC_RELEASE);
    for(;;)
    {
        cpu_wait_for_interrupt();
    }
}

static struct cpu *prepare_cpu(uint32_t index, uint32_t apic_id)
{
    struct cpu *cpu = kzalloc(sizeof(struct cpu));
    if(cpu == NULL)
    {
        panic("smp: no memory for CPU %u", index);
    }
    cpu->index = index;
    cpu->apic_id = apic_id;
    cpu->kernel_stack_top = kernel_stack_allocate();
    /* The IST stack tops travel in the TSS itself; gdt_init on the CPU writes them there again */
    for(int slot = 0; slot < IST_STACK_COUNT; slot++)
    {
        uint8_t *stack = kmalloc(IST_STACK_SIZE);
        if(stack == NULL)
        {
            panic("smp: no memory for the IST stacks of CPU %u", index);
        }
        cpu->gdt.tss.ist[slot] = (uint64_t)stack + IST_STACK_SIZE;
    }
    return cpu;
}

void smp_start(const struct limine_mp_response *response)
{
    interrupt_register(VECTOR_CALL, call_interrupt);
    boot_cpu.apic_id = apic_id();
    if(response == NULL)
    {
        kprintf("SMP: Limine gave no CPU list, running on one CPU\n");
        return;
    }
    if((response->flags & LIMINE_MP_RESPONSE_X86_64_X2APIC) != 0)
    {
        panic("smp: Limine enabled x2APIC; only xAPIC is supported yet");
    }
    if(response->bsp_lapic_id != boot_cpu.apic_id)
    {
        panic("smp: the boot CPU has APIC id %u, Limine says %u", boot_cpu.apic_id, response->bsp_lapic_id);
    }
    if(response->cpu_count > MAX_CPUS)
    {
        kprintf("SMP: %lu CPUs, using the first %d\n", response->cpu_count, MAX_CPUS);
    }
    smp_ap_page_table_root = vmm_root();

    /* One CPU at a time: the TSC check pairs it with the boot CPU */
    for(uint64_t entry = 0; entry < response->cpu_count && cpu_count() < MAX_CPUS; entry++)
    {
        struct limine_mp_info *info = response->cpus[entry];
        if(info->lapic_id == boot_cpu.apic_id)
        {
            continue;
        }
        uint32_t index = cpu_count();
        struct cpu *cpu = prepare_cpu(index, info->lapic_id);
        cpus[index] = cpu;

        __atomic_store_n(&sync_turn, 0, __ATOMIC_RELEASE);
        info->extra_argument = (uint64_t)cpu;
        /* The parked CPU polls goto_address: write it last */
        __atomic_store_n(&info->goto_address, smp_ap_trampoline, __ATOMIC_RELEASE);

        tsc_sync_boot_side();
        uint64_t deadline = time_now_ns() + AP_START_TIMEOUT_MS * 1000000ull;
        while(!__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE))
        {
            if(time_now_ns() > deadline)
            {
                panic("smp: CPU %u (APIC id %u) did not come online", index, info->lapic_id);
            }
            cpu_pause();
        }
        __atomic_store_n(&online_count, index + 1, __ATOMIC_RELEASE);
    }

    kprintf("SMP: %u CPU(s) online; TSC %s", cpu_count(), tsc_skew == 0 ? "synchronized" : "skewed");
    if(tsc_skew != 0)
    {
        kprintf(", up to %lu cycles", tsc_skew);
    }
    kprintf("\n");
}
