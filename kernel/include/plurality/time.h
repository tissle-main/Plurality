#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Time of the kernel. The source of time is the TSC: nanoseconds since time_init, converted with a multiplier, no
 * division and no lock. The local APIC timer gives periodic ticks (TIME_TICK_HZ) for the scheduler; both are calibrated
 * against the PIT at boot.
 *
 * The TSC is a usable clock only if it is invariant (constant rate in every power state); time_init reports it.
 * Synchronization of the TSC between CPUs is checked with the CPUs (stage 6)
 */

#define TIME_TICK_HZ 1000
#define NANOSECONDS_PER_SECOND ((uint64_t)1000000000)

/* Calibrates, starts the tick on the calling CPU. Interrupts are enabled by the caller */
void time_init(void);

/* Nanoseconds since time_init; never decreases on one CPU */
uint64_t time_now_ns(void);

/* Starts the periodic tick on the calling CPU, with the calibration of time_init */
void time_start_tick(void);

/* Timer ticks of the calling CPU since its tick started */
uint64_t time_ticks(void);

/* Waits at least the given time: halts between ticks while interrupts are enabled, spins for the last part */
void time_sleep_ns(uint64_t nanoseconds);

uint64_t time_tsc_hz(void);
uint64_t time_apic_timer_hz(void);

/* CPUID reports an invariant TSC */
bool time_tsc_invariant(void);
