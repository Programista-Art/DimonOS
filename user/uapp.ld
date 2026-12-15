ENTRY(_start)
OUTPUT_FORMAT("elf64-x86-64")

SECTIONS {
    . = 0x0;

    .text : {
        KEEP(*(.text.entry))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4096);
    }

    .data : {
        *(.data*)
        *(.bss*)
        *(COMMON)
        . = ALIGN(4096);
    }

    /DISCARD/ : {
        *(.eh_frame*)
        *(.comment)
        *(.note*)
    }
}
