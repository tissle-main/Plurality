/*
 * switch_stack_and_call(stack_top, function): continues on another stack. RBP is cleared, so a backtrace ends at
 * the function instead of walking into the abandoned stack. The function must not return
 */

    .text
    .globl switch_stack_and_call
switch_stack_and_call:
    movq %rdi, %rsp
    xorl %ebp, %ebp
    /* The stack top is aligned to 16: after the call pushes the return address, the callee sees the usual alignment */
    call *%rsi
    ud2

    .section .note.GNU-stack, "", @progbits
