# Multiboot 1 header constants
.set MB_ALIGN,     1 << 0
.set MB_MEMINFO,   1 << 1
.set MB_VIDEOMODE, 1 << 2
.set MB_FLAGS,     MB_ALIGN | MB_MEMINFO | MB_VIDEOMODE
.set MB_MAGIC,     0x1BADB002
.set MB_CHECKSUM,  -(MB_MAGIC + MB_FLAGS)

.section .multiboot, "a"
.align 4
.long MB_MAGIC
.long MB_FLAGS
.long MB_CHECKSUM

# A.OUT kludge fields (offsets 12..28, unused for ELF, set to 0)
.long 0   # header_addr
.long 0   # load_addr
.long 0   # load_end_addr
.long 0   # bss_end_addr
.long 0   # entry_addr

# Video mode preference fields (offsets 32..44, valid because bit 2 is set)
.long 0   # mode_type: 0 = linear framebuffer
.long 800 # width
.long 600 # height
.long 32  # depth (bpp)

# Global Descriptor Table (GDT)
.section .data
.align 16
gdt_start:
    # 0x00: Null descriptor
    .quad 0

    # 0x08: Kernel 32-bit Code Segment (Base=0, Limit=4GB, Ring 0, Exec/Read)
    .word 0xFFFF, 0x0000
    .byte 0x00, 0x9A, 0xCF, 0x00

    # 0x10: Kernel 32-bit Data Segment (Base=0, Limit=4GB, Ring 0, Read/Write)
    .word 0xFFFF, 0x0000
    .byte 0x00, 0x92, 0xCF, 0x00
gdt_end:

gdt_descriptor:
    .word gdt_end - gdt_start - 1
    .long gdt_start

.section .bss
.align 16
stack_bottom:
.skip 16384
stack_top:

.section .text
.global _start
.type _start, @function
_start:
    cli
    # Preserve Multiboot magic (EAX) and info pointer (EBX)
    mov %eax, %edi
    mov %ebx, %esi

    # Load known GDT and reload segments
    lgdt gdt_descriptor
    ljmp $0x08, $1f
1:
    mov $0x10, %cx
    mov %cx, %ds
    mov %cx, %es
    mov %cx, %fs
    mov %cx, %gs
    mov %cx, %ss
    mov $stack_top, %esp

    # Call kernel_main(uint32_t magic, uint32_t mb_info)
    push %esi           # Multiboot info pointer
    push %edi           # Multiboot magic
    call kernel_main

    cli
2:
    hlt
    jmp 2b

# --- Hardware context switch ---
# void context_switch(uint32_t **old_esp, uint32_t *new_esp);
# cdecl: 4(%esp)=old_esp, 8(%esp)=new_esp.
# Saves callee-saved regs + esp, then restores the next thread's frame.
.global context_switch
.type context_switch, @function
context_switch:
    push %ebx
    push %esi
    push %edi
    push %ebp
    mov 20(%esp), %eax      # old_esp (ptr to slot)
    mov %esp, (%eax)        # *old_esp = current esp
    mov 24(%esp), %esp      # esp = new_esp
    pop %ebp
    pop %edi
    pop %esi
    pop %ebx
    ret

# --- Interrupt Handlers / ISR Stubs ---
.extern irq0_c_handler
.extern irq1_c_handler
.extern irq12_c_handler
.extern default_isr_c_handler
.extern exception_c_handler

.macro ISR_NOERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushl $0
    pushl $\num
    jmp isr_common_stub
.endm

.macro ISR_ERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushl $\num
    jmp isr_common_stub
.endm

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

isr_common_stub:
    pushal
    cld
    push %esp
    call exception_c_handler
    add $4, %esp
    popal
    add $8, %esp
    iretl

.section .rodata
.align 4
.global isr_stub_table
isr_stub_table:
    .long isr0_stub,  isr1_stub,  isr2_stub,  isr3_stub
    .long isr4_stub,  isr5_stub,  isr6_stub,  isr7_stub
    .long isr8_stub,  isr9_stub,  isr10_stub, isr11_stub
    .long isr12_stub, isr13_stub, isr14_stub, isr15_stub
    .long isr16_stub, isr17_stub, isr18_stub, isr19_stub
    .long isr20_stub, isr21_stub, isr22_stub, isr23_stub
    .long isr24_stub, isr25_stub, isr26_stub, isr27_stub
    .long isr28_stub, isr29_stub, isr30_stub, isr31_stub

.section .text

.global irq0_stub
.type irq0_stub, @function
irq0_stub:
    pushal
    cld
    call irq0_c_handler
    popal
    iretl

.global irq1_stub
.type irq1_stub, @function
irq1_stub:
    pushal
    cld
    call irq1_c_handler
    popal
    iretl

.global irq12_stub
.type irq12_stub, @function
irq12_stub:
    pushal
    cld
    call irq12_c_handler
    popal
    iretl

.global default_isr_stub
.type default_isr_stub, @function
default_isr_stub:
    pushal
    cld
    call default_isr_c_handler
    popal
    iretl

# --- Embedded Assets ---
#ifndef DISK_IMAGE_PATH
#define DISK_IMAGE_PATH "dimon-disk.img"
#endif
.section .rodata
.align 4
.global _dimon_iso_start
.global _dimon_iso_end
_dimon_iso_start:
    .incbin DISK_IMAGE_PATH
_dimon_iso_end:

.section .note.GNU-stack,"",@progbits
