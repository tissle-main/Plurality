#include <stdbool.h>
#include <stdint.h>

#include <plurality/io.h>
#include <plurality/print.h>
#include <plurality/sched.h>
#include <plurality/smp.h>
#include <plurality/time.h>
#include <plurality/x86_64/apic.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

/* PIT channel 2: its gate and output are visible in port 0x61, so it can be polled without interrupts */
enum
{
    PIT_FREQUENCY = 1193182,
    PIT_CHANNEL2 = 0x42,
    PIT_COMMAND = 0x43,
    PIT_GATE_PORT = 0x61,
    PIT_GATE = 0x01,
    PIT_SPEAKER = 0x02,
    PIT_OUTPUT = 0x20,

    CALIBRATION_ROUNDS = 5,
    CALIBRATION_PIT_COUNT = PIT_FREQUENCY / 100,    /* 10 ms */
};

static uint64_t tsc_hz;
static uint64_t apic_timer_hz;
static uint64_t tsc_start;
/* Nanoseconds per TSC cycle in 32.32 fixed point */
static uint64_t ns_per_tsc_fixed;

/* Starts channel 2 in mode 0 (interrupt on terminal count): the output goes high after "count" periods */
static void pit_start(uint16_t count)
{
    uint8_t gate = inb(PIT_GATE_PORT) & ~(PIT_GATE | PIT_SPEAKER);
    outb(PIT_GATE_PORT, gate);
    outb(PIT_COMMAND, 0xB0);        /* channel 2, low then high byte, mode 0, binary */
    outb(PIT_CHANNEL2, count & 0xFF);
    outb(PIT_CHANNEL2, count >> 8);
    /* A rising gate starts the count */
    outb(PIT_GATE_PORT, gate | PIT_GATE);
}

static bool pit_done(void)
{
    return (inb(PIT_GATE_PORT) & PIT_OUTPUT) != 0;
}

static void sort(uint64_t *values, int count)
{
    for(int index = 1; index < count; index++)
    {
        uint64_t value = values[index];
        int position = index;
        while(position > 0 && values[position - 1] > value)
        {
            values[position] = values[position - 1];
            position--;
        }
        values[position] = value;
    }
}

/* Counts TSC cycles and APIC timer decrements in 10 ms of the PIT; the median of a few rounds */
static void calibrate(void)
{
    uint64_t tsc_rates[CALIBRATION_ROUNDS];
    uint64_t apic_rates[CALIBRATION_ROUNDS];
    for(int round = 0; round < CALIBRATION_ROUNDS; round++)
    {
        apic_timer_set(UINT32_MAX, false, true);
        pit_start(CALIBRATION_PIT_COUNT);
        uint32_t apic_before = apic_timer_current();
        uint64_t tsc_before = read_tsc();
        while(!pit_done())
        {
            cpu_pause();
        }
        uint64_t tsc_after = read_tsc();
        uint32_t apic_after = apic_timer_current();
        tsc_rates[round] = (tsc_after - tsc_before) * PIT_FREQUENCY / CALIBRATION_PIT_COUNT;
        apic_rates[round] = (uint64_t)(apic_before - apic_after) * PIT_FREQUENCY / CALIBRATION_PIT_COUNT;
    }
    apic_timer_set(0, false, true);
    sort(tsc_rates, CALIBRATION_ROUNDS);
    sort(apic_rates, CALIBRATION_ROUNDS);
    tsc_hz = tsc_rates[CALIBRATION_ROUNDS / 2];
    apic_timer_hz = apic_rates[CALIBRATION_ROUNDS / 2];
    if(tsc_hz == 0 || apic_timer_hz < TIME_TICK_HZ)
    {
        panic("time: calibration failed (TSC %lu Hz, APIC timer %lu Hz)", tsc_hz, apic_timer_hz);
    }
}

static void timer_tick(struct interrupt_frame *frame)
{
    (void)frame;
    /* One writer (this CPU), readers on any CPU */
    struct cpu *cpu = cpu_current();
    __atomic_store_n(&cpu->ticks, cpu->ticks + 1, __ATOMIC_RELEASE);
    apic_eoi();
    /* After the EOI: the tick may switch to a thread that runs long before this handler returns */
    sched_tick();
}

bool time_tsc_invariant(void)
{
    if(cpuid(0x80000000, 0).eax < 0x80000007)
    {
        return false;
    }
    return (cpuid(0x80000007, 0).edx & (1u << 8)) != 0;
}

void time_init(void)
{
    calibrate();
    /* 10^9 << 32 fits in 64 bits: 4.3 * 10^18 */
    ns_per_tsc_fixed = (NANOSECONDS_PER_SECOND << 32) / tsc_hz;
    tsc_start = read_tsc();

    interrupt_register(VECTOR_TIMER, timer_tick);
    time_start_tick();

    kprintf("Time: TSC %lu.%03lu MHz (%s), APIC timer %lu.%03lu MHz, tick %d Hz\n",
        tsc_hz / 1000000, tsc_hz / 1000 % 1000, time_tsc_invariant() ? "invariant" : "not invariant",
        apic_timer_hz / 1000000, apic_timer_hz / 1000 % 1000, TIME_TICK_HZ);
}

uint64_t time_now_ns(void)
{
    uint64_t cycles = read_tsc() - tsc_start;
    /* 64x64 -> 128 bit multiply, no division: an hour of a 5 GHz TSC is 1.8 * 10^13 cycles */
    return (uint64_t)(((unsigned __int128)cycles * ns_per_tsc_fixed) >> 32);
}

void time_start_tick(void)
{
    /* The APIC timers of all CPUs run from the same bus clock: the calibration of the boot CPU holds */
    apic_timer_set((uint32_t)(apic_timer_hz / TIME_TICK_HZ), true, false);
}

uint64_t time_ticks(void)
{
    return __atomic_load_n(&cpu_current()->ticks, __ATOMIC_ACQUIRE);
}

void time_sleep_ns(uint64_t nanoseconds)
{
    uint64_t deadline = time_now_ns() + nanoseconds;
    const uint64_t tick_ns = NANOSECONDS_PER_SECOND / TIME_TICK_HZ;
    bool can_halt = interrupts_enabled();
    for(;;)
    {
        uint64_t now = time_now_ns();
        if(now >= deadline)
        {
            return;
        }
        if(can_halt && deadline - now > tick_ns)
        {
            /* Leaves interrupts enabled, as they were */
            cpu_wait_for_interrupt();
        }
        else
        {
            cpu_pause();
        }
    }
}

uint64_t time_tsc_hz(void)
{
    return tsc_hz;
}

uint64_t time_apic_timer_hz(void)
{
    return apic_timer_hz;
}
