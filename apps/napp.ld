ENTRY(app_main)
OUTPUT_FORMAT("elf64-x86-64")

/* Flat position-independent x86_64 NAPP64 image.
 * Code/rodata sit in page 0; writable data+BSS sit at page 1 (4 KiB aligned)
 * and are materialized as zero bytes in the flat binary so image_size covers
 * the full runtime footprint when copied into g_app_region. */
SECTIONS {
    . = 0;

    .text : {
        *(.text*)
    }

    .rodata : ALIGN(16) {
        *(.rodata*)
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
