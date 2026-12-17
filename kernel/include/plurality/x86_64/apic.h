#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Interrupt controllers. The legacy 8259 PIC is remapped away from the exceptions and masked; interrupts come
 * through the local APIC of each CPU (xAPIC mode, registers in MMIO). The I/O APIC joins with the first device that
 * needs it
 */

/*
 * Enables the local APIC of the calling CPU. The first call (the boot CPU) also masks the PIC, maps the registers and
 * registers the handlers of the spurious and error vectors
 */
void apic_init(void);

/* End of interrupt: the local APIC may deliver the next interrupt of the same or lower priority */
void apic_eoi(void);

uint32_t apic_id(void);

/* A fixed interrupt with the vector to the CPU with the APIC id (xAPIC: ids up to 255) */
void apic_send_ipi(uint32_t destination, uint8_t vector);

/*
 * Local APIC timer, counting down at the bus clock divided by 16. A count of 0 stops it. "masked" counts without
 * raising the interrupt (for calibration)
 */
void apic_timer_set(uint32_t initial_count, bool periodic, bool masked);
uint32_t apic_timer_current(void);

/* The divider apic_timer_set programs: the timer frequency is the bus clock divided by it */
#define APIC_TIMER_DIVIDER 16
