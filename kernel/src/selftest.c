#include <stdbool.h>
#include <stdint.h>

#include <plurality/print.h>
#include <plurality/selftest.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

/*
 * The faulting instructions are written in assembly with fixed registers, so their length is known
 * and the handler can resume right after them
 */
enum
{
    LENGTH_UD2 = 2,             /* 0f 0b */
    LENGTH_LOAD_RAX = 3,        /* movq (%rax), %rax: 48 8b 00 */
    LENGTH_DIV_RCX = 3,         /* divq %rcx: 48 f7 f1 */
};

/* Non-canonical: bits 63..47 differ, so the access faults with #GP before any page walk */
#define NON_CANONICAL_ADDRESS 0x0000800000000000ull

/*
 * Higher-half address the kernel never maps: below the kernel image (top 2 GiB), above any direct map Limine builds
 * (it maps at most the physical memory, 0xffff8000_00000000 + up to a few TiB here)
 */
#define UNMAPPED_ADDRESS 0xFFFFFE0000000000ull

static void check(bool condition, const char *what)
{
    if(!condition)
    {
        panic("self-test failed: %s", what);
    }
}

void selftest_exceptions(void)
{
    uint64_t error_code;
    uint64_t cr2;

    exception_expect(VECTOR_INVALID_OPCODE, LENGTH_UD2);
    __asm__ volatile("ud2" : : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "ud2 raises #UD");

    /* A trap: RIP already points past int3 */
    exception_expect(VECTOR_BREAKPOINT, 0);
    __asm__ volatile("int3" : : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "int3 raises #BP");

    exception_expect(VECTOR_DIVIDE_ERROR, LENGTH_DIV_RCX);
    __asm__ volatile("xorl %%edx, %%edx\n movl $1, %%eax\n xorl %%ecx, %%ecx\n divq %%rcx"
        : : : "rax", "rcx", "rdx", "memory");
    check(exception_expected_hit(&error_code, &cr2), "division by zero raises #DE");

    uint64_t address = NON_CANONICAL_ADDRESS;
    exception_expect(VECTOR_GENERAL_PROTECTION, LENGTH_LOAD_RAX);
    __asm__ volatile("movq (%%rax), %%rax" : "+a"(address) : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "non-canonical access raises #GP");

    address = UNMAPPED_ADDRESS;
    exception_expect(VECTOR_PAGE_FAULT, LENGTH_LOAD_RAX);
    __asm__ volatile("movq (%%rax), %%rax" : "+a"(address) : : "memory");
    check(exception_expected_hit(&error_code, &cr2), "unmapped access raises #PF");
    check(cr2 == UNMAPPED_ADDRESS, "#PF reports the address in CR2");
    check((error_code & 0x7) == 0, "#PF error code: not present, read, kernel mode");

    kprintf("Self-test: exceptions ok (#UD, #BP, #DE, #GP, #PF)\n");
}

void selftest_crash(int kind)
{
    switch(kind)
    {
        case 1:
            kprintf("Crash test: ud2 nobody expects\n");
            __asm__ volatile("ud2");
            break;
        case 2:
            kprintf("Crash test: push to an unmapped stack\n");
            __asm__ volatile("movq %0, %%rsp\n pushq %%rax" : : "r"(UNMAPPED_ADDRESS + 4096) : "memory");
            break;
        default:
            panic("unknown crash test %d", kind);
    }
}
