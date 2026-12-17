#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/print.h>
#include <plurality/x86_64/cpu.h>
#include <plurality/x86_64/interrupts.h>

/* Bounds of the kernel image, from the linker script */
extern const uint8_t kernel_start[];
extern const uint8_t kernel_end[];

static const char *const exception_names[EXCEPTION_COUNT] =
{
    [VECTOR_DIVIDE_ERROR] = "Divide error",
    [VECTOR_DEBUG] = "Debug",
    [VECTOR_NMI] = "Non-maskable interrupt",
    [VECTOR_BREAKPOINT] = "Breakpoint",
    [VECTOR_OVERFLOW] = "Overflow",
    [VECTOR_BOUND_RANGE] = "Bound range exceeded",
    [VECTOR_INVALID_OPCODE] = "Invalid opcode",
    [VECTOR_DEVICE_NOT_AVAILABLE] = "Device not available",
    [VECTOR_DOUBLE_FAULT] = "Double fault",
    [VECTOR_INVALID_TSS] = "Invalid TSS",
    [VECTOR_SEGMENT_NOT_PRESENT] = "Segment not present",
    [VECTOR_STACK_FAULT] = "Stack-segment fault",
    [VECTOR_GENERAL_PROTECTION] = "General protection fault",
    [VECTOR_PAGE_FAULT] = "Page fault",
    [VECTOR_X87_FLOATING_POINT] = "x87 floating-point exception",
    [VECTOR_ALIGNMENT_CHECK] = "Alignment check",
    [VECTOR_MACHINE_CHECK] = "Machine check",
    [VECTOR_SIMD_FLOATING_POINT] = "SIMD floating-point exception",
    [VECTOR_VIRTUALIZATION] = "Virtualization exception",
    [VECTOR_CONTROL_PROTECTION] = "Control protection exception",
    [VECTOR_HYPERVISOR_INJECTION] = "Hypervisor injection exception",
    [VECTOR_VMM_COMMUNICATION] = "VMM communication exception",
    [VECTOR_SECURITY] = "Security exception",
};

/* Expected exception of a self-test: one at a time, on the boot CPU */
static struct
{
    volatile bool armed;
    volatile bool hit;
    uint64_t vector;
    uint64_t skip;
    uint64_t error_code;
    uint64_t cr2;
} expected;

void exception_expect(uint64_t vector, uint64_t skip)
{
    expected.vector = vector;
    expected.skip = skip;
    expected.hit = false;
    expected.armed = true;
}

int exception_expected_hit(uint64_t *error_code, uint64_t *cr2)
{
    expected.armed = false;
    *error_code = expected.error_code;
    *cr2 = expected.cr2;
    return expected.hit;
}

static bool in_kernel_image(uint64_t address)
{
    return address >= (uint64_t)kernel_start && address < (uint64_t)kernel_end;
}

/*
 * Return addresses along the chain of saved RBP (the kernel keeps frame pointers). Stops at a frame pointer that is not
 * aligned or not in the higher half, or at a return address outside the kernel image: the chain ends at the stack Limine
 * gave to kmain, whose RBP is not a frame
 */
static void print_backtrace(uint64_t rip, uint64_t rbp)
{
    kprintf_panic("Backtrace:\n  %016lx\n", rip);
    for(int depth = 0; depth < 32; depth++)
    {
        if(rbp == 0 || (rbp & 7) != 0 || rbp < 0xFFFF800000000000)
        {
            return;
        }
        const uint64_t *frame = (const uint64_t *)rbp;
        uint64_t return_address = frame[1];
        if(!in_kernel_image(return_address))
        {
            return;
        }
        kprintf_panic("  %016lx\n", return_address);
        rbp = frame[0];
    }
}

static void print_page_fault(uint64_t error_code, uint64_t cr2)
{
    kprintf_panic("Address %016lx: %s, %s, %s%s%s\n", cr2,
        (error_code & 1) != 0 ? "protection violation" : "page not present",
        (error_code & 2) != 0 ? "write" : "read",
        (error_code & 4) != 0 ? "user mode" : "kernel mode",
        (error_code & 8) != 0 ? ", reserved bit set" : "",
        (error_code & 16) != 0 ? ", instruction fetch" : "");
}

__attribute__((noreturn)) static void exception_panic(const struct interrupt_frame *frame)
{
    uint64_t cr2 = read_cr2();
    const char *name = frame->vector < EXCEPTION_COUNT && exception_names[frame->vector] != NULL
        ? exception_names[frame->vector] : "Unexpected interrupt";
    kprintf_panic("\nPANIC: %s (vector %lu, error code 0x%lx)\n", name, frame->vector, frame->error_code);
    if(frame->vector == VECTOR_PAGE_FAULT)
    {
        print_page_fault(frame->error_code, cr2);
    }
    kprintf_panic("RIP %016lx  CS %04lx  RFLAGS %016lx\n", frame->rip, frame->cs, frame->rflags);
    kprintf_panic("RSP %016lx  SS %04lx\n", frame->rsp, frame->ss);
    kprintf_panic("RAX %016lx  RBX %016lx  RCX %016lx  RDX %016lx\n", frame->rax, frame->rbx, frame->rcx, frame->rdx);
    kprintf_panic("RSI %016lx  RDI %016lx  RBP %016lx\n", frame->rsi, frame->rdi, frame->rbp);
    kprintf_panic("R8  %016lx  R9  %016lx  R10 %016lx  R11 %016lx\n", frame->r8, frame->r9, frame->r10, frame->r11);
    kprintf_panic("R12 %016lx  R13 %016lx  R14 %016lx  R15 %016lx\n", frame->r12, frame->r13, frame->r14, frame->r15);
    kprintf_panic("CR0 %016lx  CR2 %016lx  CR3 %016lx  CR4 %016lx\n", read_cr0(), cr2, read_cr3(), read_cr4());
    print_backtrace(frame->rip, frame->rbp);
    panic("stopped after %s", name);
}

static interrupt_handler handlers[VECTOR_COUNT];

void interrupt_dispatch(struct interrupt_frame *frame)
{
    if(expected.armed && frame->vector == expected.vector)
    {
        expected.armed = false;
        expected.hit = true;
        expected.error_code = frame->error_code;
        expected.cr2 = read_cr2();
        if(expected.skip == EXCEPTION_RESUME_RETURN)
        {
            /* Pop the return address the call pushed */
            frame->rip = *(const uint64_t *)frame->rsp;
            frame->rsp += 8;
            return;
        }
        /* Faults point at the faulting instruction, traps (breakpoint) already past it */
        frame->rip += expected.skip;
        return;
    }
    if(frame->vector >= EXCEPTION_COUNT && frame->vector < VECTOR_COUNT)
    {
        interrupt_handler handler = __atomic_load_n(&handlers[frame->vector], __ATOMIC_ACQUIRE);
        if(handler != NULL)
        {
            handler(frame);
            return;
        }
    }
    exception_panic(frame);
}

void interrupt_register(uint64_t vector, interrupt_handler handler)
{
    if(vector < EXCEPTION_COUNT || vector >= VECTOR_COUNT)
    {
        panic("interrupt_register: vector %lu is not for devices", vector);
    }
    __atomic_store_n(&handlers[vector], handler, __ATOMIC_RELEASE);
}
