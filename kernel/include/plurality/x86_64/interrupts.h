#pragma once

#include <stdint.h>

/* Exception vectors of x86-64 */
enum
{
    VECTOR_DIVIDE_ERROR = 0,
    VECTOR_DEBUG = 1,
    VECTOR_NMI = 2,
    VECTOR_BREAKPOINT = 3,
    VECTOR_OVERFLOW = 4,
    VECTOR_BOUND_RANGE = 5,
    VECTOR_INVALID_OPCODE = 6,
    VECTOR_DEVICE_NOT_AVAILABLE = 7,
    VECTOR_DOUBLE_FAULT = 8,
    VECTOR_INVALID_TSS = 10,
    VECTOR_SEGMENT_NOT_PRESENT = 11,
    VECTOR_STACK_FAULT = 12,
    VECTOR_GENERAL_PROTECTION = 13,
    VECTOR_PAGE_FAULT = 14,
    VECTOR_X87_FLOATING_POINT = 16,
    VECTOR_ALIGNMENT_CHECK = 17,
    VECTOR_MACHINE_CHECK = 18,
    VECTOR_SIMD_FLOATING_POINT = 19,
    VECTOR_VIRTUALIZATION = 20,
    VECTOR_CONTROL_PROTECTION = 21,
    VECTOR_HYPERVISOR_INJECTION = 28,
    VECTOR_VMM_COMMUNICATION = 29,
    VECTOR_SECURITY = 30,

    VECTOR_COUNT = 256,
    EXCEPTION_COUNT = 32,

    /* Device interrupts. The local APIC delivers by priority class (vector / 16): the timer is above the devices */
    VECTOR_TIMER = 0xD0,
    /* Another CPU made a thread ready here */
    VECTOR_RESCHEDULE = 0xD8,
    /* Calls from other CPUs (smp_call_others, TLB shootdown): above the timer */
    VECTOR_CALL = 0xF0,
    /* The legacy PIC is remapped here and masked; only its spurious interrupts (IRQ 7 and 15) can still arrive */
    VECTOR_PIC_BASE = 0xE0,
    VECTOR_APIC_ERROR = 0xFE,
    VECTOR_APIC_SPURIOUS = 0xFF,
};

/*
 * State saved on interrupt entry, lowest address first: the general registers pushed by the stub
 * (interrupts.S), the vector and error code (0 for vectors without one), then the frame pushed by the CPU
 */
struct interrupt_frame
{
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

/*
 * Handler of a vector from EXCEPTION_COUNT up. Runs with interrupts disabled on the interrupted stack; it must not
 * take a lock that the interrupted code may hold (spinlocks do not disable interrupts yet) and must send the EOI
 * itself if the source needs one
 */
typedef void (*interrupt_handler)(struct interrupt_frame *frame);
void interrupt_register(uint64_t vector, interrupt_handler handler);

/* Fills the IDT with the stubs of all 256 vectors and loads it on the calling CPU */
void idt_init(void);

/* Loads the IDT that idt_init filled (the other CPUs share it) */
void idt_load(void);

/* Called by the stubs with interrupts disabled. Returns to the interrupted code if the frame was handled */
void interrupt_dispatch(struct interrupt_frame *frame);

/*
 * Self-tests of the kernel: the next exception with this vector is expected. The handler records it and resumes
 * "skip" bytes after the faulting instruction instead of panicking. With EXCEPTION_RESUME_RETURN it returns to the
 * caller instead, as if the faulting code were a function that executed "ret" (for a call to a non-executable page)
 */
#define EXCEPTION_RESUME_RETURN UINT64_MAX
void exception_expect(uint64_t vector, uint64_t skip);

/* True if the expected exception happened since exception_expect; its error code and CR2 at that moment */
int exception_expected_hit(uint64_t *error_code, uint64_t *cr2);
