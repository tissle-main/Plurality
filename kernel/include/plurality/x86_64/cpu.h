#pragma once

#include <stdint.h>

/* Control registers and descriptor table loads */

static inline uint64_t read_cr2(void)
{
    uint64_t value;
    __asm__ volatile("mov %%cr2, %0" : "=r"(value));
    return value;
}

static inline uint64_t read_cr3(void)
{
    uint64_t value;
    __asm__ volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

static inline uint64_t read_cr0(void)
{
    uint64_t value;
    __asm__ volatile("mov %%cr0, %0" : "=r"(value));
    return value;
}

static inline uint64_t read_cr4(void)
{
    uint64_t value;
    __asm__ volatile("mov %%cr4, %0" : "=r"(value));
    return value;
}

static inline void write_cr3(uint64_t value)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(value) : "memory");
}

static inline uint64_t read_msr(uint32_t msr)
{
    uint32_t low;
    uint32_t high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void write_msr(uint32_t msr, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

/* Drops the TLB entry of one page on the calling CPU */
static inline void invlpg(uint64_t address)
{
    __asm__ volatile("invlpg (%0)" : : "r"(address) : "memory");
}

#define MSR_EFER 0xC0000080u
#define EFER_NXE ((uint64_t)1 << 11)

/*
 * Switches to the given stack and calls the function there. It must not return: the old stack is abandoned
 * (x86_64/stack.S)
 */
__attribute__((noreturn)) void switch_stack_and_call(uint64_t stack_top, void (*function)(void));

/* Operand of lgdt and lidt */
struct __attribute__((packed)) descriptor_table_register
{
    uint16_t limit;
    uint64_t base;
};
