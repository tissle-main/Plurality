/* Plurality kernel: higher half, loaded by Limine */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(kmain)

PHDRS
{
    limine_requests PT_LOAD;
    text PT_LOAD;
    rodata PT_LOAD;
    data PT_LOAD;
}

SECTIONS
{
    /* The top 2 GiB: required by -mcmodel=kernel */
    . = 0xffffffff80000000;
    kernel_start = .;

    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    /* Section bounds: the kernel maps every section with its own permissions (vmm.c) */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    kernel_text_start = .;
    .text : {
        *(.text .text.*)
    } :text
    kernel_text_end = .;

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    kernel_rodata_start = .;
    .rodata : {
        *(.rodata .rodata.*)
    } :rodata
    kernel_rodata_end = .;

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    kernel_data_start = .;
    .data : {
        *(.data .data.*)
    } :data

    /* Inside the data segment: Limine zeroes the part of the segment past the file data */
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
    }
}
