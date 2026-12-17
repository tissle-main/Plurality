/*
 * smp_ap_trampoline(struct limine_mp_info *info): where Limine sends a started CPU. It runs on Limine's page tables
 * and stack, both in bootloader memory. Before anything touches the stack it enables no-execute (the kernel's page
 * tables use the NX bit), loads the kernel's page tables and moves to the CPU's kernel stack. The struct cpu comes in
 * info->extra_argument (offset 24); its kernel stack top is at offset 8
 */

    .text
    .globl smp_ap_trampoline
smp_ap_trampoline:
    movq %rdi, %r8
    movl $0xC0000080, %ecx
    rdmsr
    orl $(1 << 11), %eax
    wrmsr
    movq smp_ap_page_table_root(%rip), %rax
    movq %rax, %cr3
    movq 24(%r8), %rax
    movq 8(%rax), %rsp
    xorl %ebp, %ebp
    movq %rax, %rdi
    call smp_ap_main
    ud2

    .section .note.GNU-stack, "", @progbits
