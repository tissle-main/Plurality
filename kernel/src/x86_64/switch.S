/*
 * context_switch(uint64_t *save_rsp, uint64_t load_rsp): saves the callee-saved registers on the current stack, stores
 * the stack pointer, and continues on the other stack where it saved them. Called with interrupts disabled; each side
 * restores its own interrupt flag afterwards. No FPU or SSE state: the kernel does not use them
 */

    .text
    .globl context_switch
context_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

/* Where a new thread starts: context_switch "returns" here (sched.c builds the frame) */
    .globl thread_entry_trampoline
thread_entry_trampoline:
    xorl %ebp, %ebp
    call thread_start
    ud2

    .section .note.GNU-stack, "", @progbits
