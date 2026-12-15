ENTRY(_start)
OUTPUT_FORMAT("elf64-x86-64")

KERNEL_VMA = 0xFFFFFFFF80000000;
KERNEL_LMA = 0x00200000; /* 2 MiB aligned for Multiboot2 relocatable loading */

PHDRS {
    boot_rx PT_LOAD FLAGS(5); /* R-X: Multiboot2 header + 32-bit trampoline */
    boot_rw PT_LOAD FLAGS(6); /* RW-: Boot GDT + boot page tables + boot stack */
    text    PT_LOAD FLAGS(5); /* R-X: Higher-half kernel text */
    rodata  PT_LOAD FLAGS(4); /* R--: Higher-half read-only data + embedded disk */
    data    PT_LOAD FLAGS(6); /* RW-: Higher-half data + bss */
}

SECTIONS {
    . = KERNEL_LMA;
    _kernel_phys_start = .;

    .multiboot ALIGN(8) : {
        KEEP(*(.multiboot))
    } :boot_rx

    .boot.text ALIGN(4K) : {
        *(.boot.text*)
    } :boot_rx

    .boot.data ALIGN(4K) : {
        *(.boot.data*)
    } :boot_rw

    .boot.bss ALIGN(4K) (NOLOAD) : {
        *(.boot.bss*)
        . = ALIGN(4K);
    } :boot_rw

    /* Transition to higher-half VMA at 0xFFFFFFFF80000000 + phys */
    . += KERNEL_VMA;
    _kernel_vma_start = .;

    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_VMA) {
        _text_start = .;
        *(.text*)
        . = ALIGN(4K);
        _text_end = .;
    } :text

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_VMA) {
        _rodata_start = .;
        *(.rodata*)
        . = ALIGN(8);
        _ex_table_start = .;
        KEEP(*(.ex_table))
        _ex_table_end = .;
        . = ALIGN(8);
        _smap_patch_start = .;
        KEEP(*(.smap_patch))
        _smap_patch_end = .;
        . = ALIGN(4K);
        _rodata_end = .;
    } :rodata

    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_VMA) {
        *(.data*)
    } :data

    .bss ALIGN(4K) : AT(ADDR(.bss) - KERNEL_VMA) {
        *(COMMON)
        *(.bss*)
        . = ALIGN(4K);
    } :data

    _kernel_vma_end = .;
    _kernel_phys_end = . - KERNEL_VMA;
    _kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.comment)
    }
}
