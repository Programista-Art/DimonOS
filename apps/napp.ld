ENTRY(app_main)
OUTPUT_FORMAT("elf64-x86-64")

/* Flat position-independent x86_64 NAPP64 image.
 * Executable .text and read-only .rodata come first, padded to a 4 KiB
 * boundary (_napp_code_end -> header.code_size, mapped R-X). Writable .data
 * and .bss follow on the next 4 KiB page (mapped RW- + NX) and are
 * materialized in the flat binary so image_size covers the full runtime
 * footprint when loaded into the dedicated NAPP64 W^X region. */
SECTIONS {
    . = 0;

    .text : {
        *(.text.entry)
        *(SORT_BY_NAME(.text.*))
        *(.text)
    }

    .rodata : ALIGN(16) {
        *(.rodata*)
        . = ALIGN(4K);
        _napp_code_end = .;
    }

    .data : ALIGN(4K) {
        *(.data*)
        *(COMMON)
        *(.bss*)
        . = ALIGN(16);
        BYTE(0)
    }

    /DISCARD/ : {
        *(.eh_frame*)
        *(.comment)
        *(.note*)
    }
}
