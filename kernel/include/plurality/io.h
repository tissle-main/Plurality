#pragma once

#include <stdint.h>

/* Port I/O and basic CPU control */

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

static inline void cpu_pause(void)
{
    __asm__ volatile("pause");
}

/* Stops this CPU forever: interrupts off, then halt */
__attribute__((noreturn)) static inline void cpu_halt_forever(void)
{
    for(;;)
    {
        __asm__ volatile("cli; hlt");
    }
}
