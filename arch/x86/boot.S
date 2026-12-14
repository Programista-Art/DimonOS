# Multiboot 2 header constants
.set MB2_MAGIC,    0xE85250D6
.set MB2_ARCH,     0
.set MB2_LENGTH,   mb2_header_end - mb2_header_start
.set MB2_CHECKSUM, -(MB2_MAGIC + MB2_ARCH + MB2_LENGTH)

.section .multiboot, "a"
.align 8
mb2_header_start:
    .long MB2_MAGIC
    .long MB2_ARCH
    .long MB2_LENGTH
    .long MB2_CHECKSUM

    # Tag 5: Framebuffer preference (800x600x32 linear framebuffer)
    .align 8
mb2_fb_tag_start:
    .word 5
    .word 0
    .long mb2_fb_tag_end - mb2_fb_tag_start
    .long 800
    .long 600
    .long 32
mb2_fb_tag_end:

    # End tag
    .align 8
    .word 0
    .word 0
    .long 8
mb2_header_end:

# Global Descriptor Tables (64-bit long mode + 32-bit protected mode)
.section .data
.align 16
gdt64_start:
    # 0x00: Null descriptor
    .quad 0
    # 0x08: 64-bit Kernel Code Segment (L=1, D=0, P=1, DPL=0, S=1, Type=0xA)
    .quad 0x00AF9A000000FFFF
    # 0x10: 64-bit Kernel Data Segment (D=1, P=1, DPL=0, S=1, Type=0x2)
    .quad 0x00CF92000000FFFF
    # 0x18: 32-bit Compatibility Code Segment (L=0, D=1, P=1, DPL=0, S=1, Type=0xA)
    .quad 0x00CF9A000000FFFF
gdt64_end:

gdt64_descriptor:
    .word gdt64_end - gdt64_start - 1
    .long gdt64_start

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

.global g_boot_long_mode_ok
.global g_boot_efer_lo
g_boot_long_mode_ok:
    .long 0
g_boot_efer_lo:
    .long 0

.section .bss
.align 4096
boot_pml4:
    .skip 4096
boot_pdpt:
    .skip 4096
boot_pd:
    .skip 4096 * 4

.align 16
stack_bottom:
.skip 16384
stack_top:

.section .text
.code32
.global _start
.type _start, @function
_start:
    cli
    # Preserve Multiboot2 magic (EAX) and info pointer (EBX)
    mov %eax, %edi
    mov %ebx, %esi
    mov $stack_top, %esp

    # Verify CPUID extended function and Long Mode (bit 29)
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb no_long_mode
    mov $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz no_long_mode

    # Zero boot page tables (PML4 + PDPT + 4 PDs = 6 pages = 6144 dwords)
    push %edi
    mov $boot_pml4, %edi
    xor %eax, %eax
    mov $(6 * 1024), %ecx
    cld
    rep stosl
    pop %edi

    # PML4[0] -> boot_pdpt | Present | Writable
    mov $boot_pdpt, %eax
    or $0x03, %eax
    mov %eax, boot_pml4

    # PDPT[0..3] -> boot_pd[0..3] | Present | Writable (4 GiB identity map)
    mov $boot_pd, %eax
    or $0x03, %eax
    mov $boot_pdpt, %ebx
    mov $4, %ecx
1:
    mov %eax, (%ebx)
    add $4096, %eax
    add $8, %ebx
    loop 1b

    # Populate 2048 x 2 MiB identity pages in boot_pd (0 .. 4 GiB)
    mov $boot_pd, %ebx
    mov $0x00000083, %eax      # Present | Writable | PS (2 MiB)
    mov $2048, %ecx
2:
    mov %eax, (%ebx)
    movl $0, 4(%ebx)
    add $0x00200000, %eax
    add $8, %ebx
    loop 2b

    # Enable PAE (CR4.PAE = bit 5)
    mov %cr4, %eax
    or $(1 << 5), %eax
    mov %eax, %cr4

    # Load PML4 physical address into CR3
    mov $boot_pml4, %eax
    mov %eax, %cr3

    # Set EFER.LME (bit 8 in MSR 0xC0000080)
    mov $0xC0000080, %ecx
    rdmsr
    or $(1 << 8), %eax
    wrmsr

    # Enable paging (CR0.PG = bit 31) -> activates IA-32e compatibility mode
    mov %cr0, %eax
    or $(1 << 31), %eax
    mov %eax, %cr0

    # Load 64-bit GDT and far jump into 64-bit long mode
    lgdt gdt64_descriptor
    ljmp $0x08, $long_mode_trampoline

no_long_mode:
    cli
    hlt
    jmp no_long_mode

.code64
long_mode_trampoline:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    # Record IA32_EFER (confirming EFER.LMA = bit 10) while executing in 64-bit mode
    mov $0xC0000080, %ecx
    rdmsr
    movl %eax, g_boot_efer_lo(%rip)
    movl $1, g_boot_long_mode_ok(%rip)

    # Step 1 only: transition back to 32-bit protected mode so the i386 C kernel
    # runs and passes regression until Step 2 switches the kernel build to -m64.
    sub $8, %rsp
    movl $compat32_return, (%rsp)
    movl $0x18, 4(%rsp)
    lretl

.code32
compat32_return:
    # Disable paging (CR0.PG = 0)
    mov %cr0, %eax
    and $~(1 << 31), %eax
    mov %eax, %cr0

    # Clear EFER.LME
    mov $0xC0000080, %ecx
    rdmsr
    and $~(1 << 8), %eax
    wrmsr

    # Disable PAE (CR4.PAE = 0)
    mov %cr4, %eax
    and $~(1 << 5), %eax
    mov %eax, %cr4

    # Load 32-bit GDT and reload segments
    lgdt gdt_descriptor
    ljmp $0x08, $3f
3:
    mov $0x10, %cx
    mov %cx, %ds
    mov %cx, %es
    mov %cx, %fs
    mov %cx, %gs
    mov %cx, %ss
    mov $stack_top, %esp

    # Call kernel_main(uint32_t magic, uint32_t mb_info)
    push %esi           # Multiboot2 info pointer
    push %edi           # Multiboot2 magic
    call kernel_main

    cli
4:
    hlt
    jmp 4b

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
