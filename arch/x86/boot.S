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

# Low-memory boot GDT (used during 32-bit -> 64-bit transition)
.section .boot.data, "aw"
.align 16
gdt64_low:
    .quad 0
    .quad 0x00AF9A000000FFFF   # 0x08: 64-bit Kernel Code
    .quad 0x00CF92000000FFFF   # 0x10: 64-bit Kernel Data
gdt64_low_end:

gdt64_low_ptr:
    .word gdt64_low_end - gdt64_low - 1
    .long gdt64_low

# Low-memory boot page tables and temporary boot stack
.section .boot.bss, "aw", @nobits
.align 4096
.global boot_pml4
boot_pml4:
    .skip 4096
boot_pdpt_lo:
    .skip 4096
boot_pd_lo:
    .skip 4096 * 4
boot_pdpt_hi:
    .skip 4096
boot_pd_hi:
    .skip 4096

.align 16
boot_stack_bottom:
    .skip 4096
boot_stack_top:

# 32-bit Multiboot2 entry & Long Mode trampoline
.section .boot.text, "ax"
.code32
.global _start
.type _start, @function
_start:
    cli
    # Preserve Multiboot2 magic (EAX) and info physical pointer (EBX)
    mov %eax, %edi
    mov %ebx, %esi
    mov $boot_stack_top, %esp

    # Verify CPUID extended leaf, Long Mode (EDX bit 29), and NX/XD (EDX bit 20)
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb no_long_mode
    mov $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz no_long_mode
    xor %ebp, %ebp
    test $(1 << 20), %edx
    jz 0f
    mov $1, %ebp
0:

    # Zero boot page tables (PML4 + PDPT_lo + 4 PD_lo + PDPT_hi + PD_hi = 8 pages)
    push %edi
    mov $boot_pml4, %edi
    xor %eax, %eax
    mov $(8 * 1024), %ecx
    cld
    rep stosl
    pop %edi

    # PML4[0] -> boot_pdpt_lo | P | RW (identity map 0..4 GiB)
    mov $boot_pdpt_lo, %eax
    or $0x03, %eax
    mov %eax, boot_pml4

    # PML4[511] -> boot_pdpt_hi | P | RW (higher half 0xFFFFFFFF80000000..)
    mov $boot_pdpt_hi, %eax
    or $0x03, %eax
    mov %eax, boot_pml4 + 511 * 8

    # PDPT_lo[0..3] -> boot_pd_lo[0..3] | P | RW
    mov $boot_pd_lo, %eax
    or $0x03, %eax
    mov $boot_pdpt_lo, %ebx
    mov $4, %ecx
1:
    mov %eax, (%ebx)
    add $4096, %eax
    add $8, %ebx
    loop 1b

    # Populate 2048 x 2 MiB identity pages in boot_pd_lo (0 .. 4 GiB)
    mov $boot_pd_lo, %ebx
    mov $0x00000083, %eax      # Present | Writable | PS (2 MiB)
    mov $2048, %ecx
2:
    mov %eax, (%ebx)
    movl $0, 4(%ebx)
    add $0x00200000, %eax
    add $8, %ebx
    loop 2b

    # PDPT_hi[510] -> boot_pd_hi | P | RW (0xFFFFFFFF80000000 .. 0xFFFFFFFFBFFFFFFF -> phys 0..1 GiB)
    mov $boot_pd_hi, %eax
    or $0x03, %eax
    mov %eax, boot_pdpt_hi + 510 * 8

    # Populate 512 x 2 MiB pages in boot_pd_hi (0 .. 1 GiB)
    mov $boot_pd_hi, %ebx
    mov $0x00000083, %eax      # Present | Writable | PS (2 MiB)
    mov $512, %ecx
3:
    mov %eax, (%ebx)
    movl $0, 4(%ebx)
    add $0x00200000, %eax
    add $8, %ebx
    loop 3b

    # Enable PAE only (CR4.PAE = bit 5), clearing any stray firmware/bootloader bits
    mov $(1 << 5), %eax
    mov %eax, %cr4

    # Load PML4 physical address into CR3
    mov $boot_pml4, %eax
    mov %eax, %cr3

    # Enable IA32_EFER.LME (bit 8) and IA32_EFER.NXE (bit 11 if supported)
    mov $0xC0000080, %ecx
    rdmsr
    or $(1 << 8), %eax
    test %ebp, %ebp
    jz 4f
    or $(1 << 11), %eax
4:
    wrmsr

    # Enable paging (CR0.PG = bit 31) and supervisor write-protect (CR0.WP = bit 16),
    # clearing EM, TS, NW, and CD.
    mov %cr0, %eax
    and $~((1 << 2) | (1 << 3) | (1 << 29) | (1 << 30)), %eax
    or $((1 << 31) | (1 << 16)), %eax
    mov %eax, %cr0

    # Load 64-bit GDT and far-jump into 64-bit long mode
    lgdt gdt64_low_ptr
    ljmp $0x08, $long_mode_low

no_long_mode:
    cli
    hlt
    jmp no_long_mode

.code64
long_mode_low:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    # Jump to higher-half kernel at 0xFFFFFFFF80xxxxxx
    movabs $long_mode_high, %rax
    jmp *%rax

# ================= Higher-Half 64-bit Kernel Sections =================
.section .data
.align 16
.global gdt64_high
gdt64_high:
    .quad 0                    # 0x00: Null
    .quad 0x00AF9A000000FFFF   # 0x08: 64-bit Kernel Code
    .quad 0x00CF92000000FFFF   # 0x10: 64-bit Kernel Data
    .quad 0                    # 0x18: 64-bit TSS low qword (filled by tss_init)
    .quad 0                    # 0x20: 64-bit TSS high qword (filled by tss_init)
gdt64_high_end:

.global gdt64_high_ptr
gdt64_high_ptr:
    .word gdt64_high_end - gdt64_high - 1
    .quad gdt64_high

.global g_boot_long_mode_ok
.global g_boot_efer_lo
.global g_boot_nx_ok
g_boot_long_mode_ok:
    .long 0
g_boot_efer_lo:
    .long 0
g_boot_nx_ok:
    .long 0

.section .bss
.align 4096
.global kernel_stack_guard
.global kernel_stack_bottom
.global kernel_stack_top
kernel_stack_guard:
    .skip 4096
kernel_stack_bottom:
    .skip 16384
kernel_stack_top:

.section .text
.code64
long_mode_high:
    # Reload higher-half GDTR and segments
    lgdt gdt64_high_ptr(%rip)
    pushq $0x08
    leaq 1f(%rip), %rax
    pushq %rax
    lretq
1:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    # Switch to higher-half 16-byte aligned kernel stack
    leaq kernel_stack_top(%rip), %rsp

    # Record CPUID NX support flag and IA32_EFER in higher-half globals
    movl %ebp, g_boot_nx_ok(%rip)
    xor %rbp, %rbp
    mov $0xC0000080, %ecx
    rdmsr
    movl %eax, g_boot_efer_lo(%rip)
    movl $1, g_boot_long_mode_ok(%rip)

    # Zero-extend 32-bit Multiboot2 args for SysV x86_64 kernel_main(rdi, rsi)
    movl %edi, %edi
    movl %esi, %esi
    cld
    call kernel_main

    cli
2:
    hlt
    jmp 2b

# --- Hardware context switch (SysV x86_64 ABI) ---
# void context_switch(uintptr_t **old_rsp, uintptr_t *new_rsp);
# Saves callee-saved registers (rbx, rbp, r12-r15) and switches stacks.
.global context_switch
.type context_switch, @function
context_switch:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq

#ifdef DIMON_SELFTEST
# int sysv_abi_check_yield(void);
# Verifies 16-byte SysV ABI alignment at entry (RSP % 16 == 8) and that all
# callee-saved registers (rbx, rbp, r12-r15) survive a full context_switch.
.extern thread_yield
.global sysv_abi_check_yield
.type sysv_abi_check_yield, @function
sysv_abi_check_yield:
    movq %rsp, %rax
    andq $15, %rax
    cmpq $8, %rax
    jne .Labi_fail_early

    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp

    movabs $0x1122334455667788, %rbx
    movabs $0x2233445566778899, %rbp
    movabs $0x33445566778899AA, %r12
    movabs $0x445566778899AABB, %r13
    movabs $0x5566778899AABBCC, %r14
    movabs $0x66778899AABBCCDD, %r15

    call thread_yield

    xorq %rcx, %rcx
    movabs $0x1122334455667788, %rax
    cmpq %rax, %rbx
    jne .Labi_done
    movabs $0x2233445566778899, %rax
    cmpq %rax, %rbp
    jne .Labi_done
    movabs $0x33445566778899AA, %rax
    cmpq %rax, %r12
    jne .Labi_done
    movabs $0x445566778899AABB, %rax
    cmpq %rax, %r13
    jne .Labi_done
    movabs $0x5566778899AABBCC, %rax
    cmpq %rax, %r14
    jne .Labi_done
    movabs $0x66778899AABBCCDD, %rax
    cmpq %rax, %r15
    jne .Labi_done
    movq $1, %rcx

.Labi_done:
    movq %rcx, %rax
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq

.Labi_fail_early:
    xorl %eax, %eax
    retq
#endif /* DIMON_SELFTEST */

# --- 64-bit Interrupt / Exception Stubs ---
.extern irq0_c_handler
.extern irq1_c_handler
.extern irq12_c_handler
.extern default_pic_master_c_handler
.extern default_pic_slave_c_handler
.extern default_isr_c_handler
.extern exception_c_handler

.macro PUSH_ALL_GPRS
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
.endm

.macro POP_ALL_GPRS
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
.endm

.macro ISR_NOERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushq $0
    pushq $\num
    jmp isr_common_stub
.endm

.macro ISR_ERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushq $\num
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
    PUSH_ALL_GPRS
    movq %rsp, %rdi
    cld
    call exception_c_handler
    POP_ALL_GPRS
    addq $16, %rsp
    iretq

.section .rodata
.align 8
.global isr_stub_table
isr_stub_table:
    .quad isr0_stub,  isr1_stub,  isr2_stub,  isr3_stub
    .quad isr4_stub,  isr5_stub,  isr6_stub,  isr7_stub
    .quad isr8_stub,  isr9_stub,  isr10_stub, isr11_stub
    .quad isr12_stub, isr13_stub, isr14_stub, isr15_stub
    .quad isr16_stub, isr17_stub, isr18_stub, isr19_stub
    .quad isr20_stub, isr21_stub, isr22_stub, isr23_stub
    .quad isr24_stub, isr25_stub, isr26_stub, isr27_stub
    .quad isr28_stub, isr29_stub, isr30_stub, isr31_stub

.section .text
.global irq0_stub
.type irq0_stub, @function
irq0_stub:
    PUSH_ALL_GPRS
    cld
    call irq0_c_handler
    POP_ALL_GPRS
    iretq

.global irq1_stub
.type irq1_stub, @function
irq1_stub:
    PUSH_ALL_GPRS
    cld
    call irq1_c_handler
    POP_ALL_GPRS
    iretq

.global irq12_stub
.type irq12_stub, @function
irq12_stub:
    PUSH_ALL_GPRS
    cld
    call irq12_c_handler
    POP_ALL_GPRS
    iretq

.global default_pic_master_stub
.type default_pic_master_stub, @function
default_pic_master_stub:
    PUSH_ALL_GPRS
    cld
    call default_pic_master_c_handler
    POP_ALL_GPRS
    iretq

.global default_pic_slave_stub
.type default_pic_slave_stub, @function
default_pic_slave_stub:
    PUSH_ALL_GPRS
    cld
    call default_pic_slave_c_handler
    POP_ALL_GPRS
    iretq

.global default_isr_stub
.type default_isr_stub, @function
default_isr_stub:
    PUSH_ALL_GPRS
    cld
    call default_isr_c_handler
    POP_ALL_GPRS
    iretq

# --- Embedded Assets ---
#ifndef DISK_IMAGE_PATH
#define DISK_IMAGE_PATH "dimon-disk.img"
#endif
.section .rodata
.align 8
.global _dimon_iso_start
.global _dimon_iso_end
_dimon_iso_start:
    .incbin DISK_IMAGE_PATH
_dimon_iso_end:

.section .note.GNU-stack,"",@progbits
