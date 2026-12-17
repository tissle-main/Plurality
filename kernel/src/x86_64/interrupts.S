/*
 * Entry stubs of all 256 interrupt vectors. Every stub is 16 bytes long, so the IDT finds the stub of a vector
 * at interrupt_stubs + 16 * vector. A stub pushes 0 in place of the error code for vectors without one, then
 * the vector, and jumps to the common part, which saves the general registers and calls interrupt_dispatch.
 *
 * Stack alignment: in long mode the CPU aligns RSP to 16 bytes before it pushes its frame (5 words). With the error
 * code, the vector and 15 registers that is 22 words, so RSP is still aligned to 16 at the call.
 */

    .altmacro
    .text

    .macro INTERRUPT_STUB vector
    .balign 16
    /* Vectors with an error code pushed by the CPU */
    .if (\vector == 8) || (\vector == 10) || (\vector == 11) || (\vector == 12) || (\vector == 13) || (\vector == 14) || (\vector == 17) || (\vector == 21) || (\vector == 29) || (\vector == 30)
    .else
    pushq $0
    .endif
    pushq $\vector
    jmp interrupt_common
    .endm

    .balign 16
    .globl interrupt_stubs
interrupt_stubs:
    .set vector, 0
    .rept 256
    INTERRUPT_STUB %vector
    .set vector, vector + 1
    .endr
    .balign 16
    .globl interrupt_stubs_end
interrupt_stubs_end:

interrupt_common:
    cld
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %rdi
    call interrupt_dispatch
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    /* The vector and the error code */
    addq $16, %rsp
    iretq

    .section .note.GNU-stack, "", @progbits
