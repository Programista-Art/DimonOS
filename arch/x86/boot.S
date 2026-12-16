# Multiboot 2 header constants
.set MB2_MAGIC,    0xE85250D6
.set MB2_ARCH,     0
.set MB2_LENGTH,   mb2_header_end - mb2_header_start
.set MB2_CHECKSUM, -(MB2_MAGIC + MB2_ARCH + MB2_LENGTH)

#ifndef MB2_RELOC_PREF
#define MB2_RELOC_PREF 2 /* 2 = MULTIBOOT_LOAD_PREFERENCE_HIGH */
#endif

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

    # Tag 10: Relocatable header tag (24 bytes, 2 MiB aligned, < 2 GiB)
    .align 8
mb2_reloc_tag_start:
    .word 10                    # MULTIBOOT_HEADER_TAG_RELOCATABLE
    .word 0                     # flags = 0 (required)
    .long mb2_reloc_tag_end - mb2_reloc_tag_start
    .long 0x00200000            # min_addr = 2 MiB (matches KERNEL_LMA)
    .long 0x7F000000            # max_addr = 2 GiB - 16 MiB
    .long 0x00200000            # align = 2 MiB
    .long MB2_RELOC_PREF        # preference
mb2_reloc_tag_end:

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

boot_err_missing_tag21:
    .asciz "\r\n[BOOT] FATAL: kernel relocated (EIP delta != 0) but Multiboot2 Tag 21 is missing!\r\nSystem halted.\r\n"
boot_err_delta_mismatch:
    .asciz "\r\n[BOOT] FATAL: Multiboot2 Tag 21 load_base_addr delta does not match runtime EIP delta!\r\nSystem halted.\r\n"
boot_err_no_long_mode:
    .asciz "\r\n[BOOT] FATAL: CPU does not support x86_64 Long Mode!\r\nSystem halted.\r\n"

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

# 32-bit Multiboot2 entry & Position-Independent Long Mode trampoline
.section .boot.text, "ax"
.code32
.extern _kernel_phys_start
.global _start
.type _start, @function
_start:
    cli
    # Preserve Multiboot2 magic (EAX) and info physical pointer (EBX).
    # ESP is undefined on Multiboot2 entry; find Tag 21 (load_base_addr)
    # using registers only before setting up the relocated boot stack.
    mov %eax, %edi
    mov %ebx, %esi

    xor %edx, %edx              # EDX = tag21_delta (default 0)
    cmp $0x36D76289, %edi
    jne .Lmb2_tag21_missing
    test %esi, %esi
    jz .Lmb2_tag21_missing
    mov (%esi), %ecx            # ECX = mb2 total_size
    cmp $16, %ecx
    jb .Lmb2_tag21_missing
    cmp $0x100000, %ecx
    ja .Lmb2_tag21_missing
    mov %esi, %ebp
    add %ecx, %ebp              # EBP = mb2_end
    jc .Lmb2_tag21_missing      # 32-bit address overflow guard
    lea 8(%esi), %ebx           # EBX = first tag
.Lmb2_tag_loop:
    cmp %ebp, %ebx
    jae .Lmb2_tag21_missing
    mov %ebp, %eax
    sub %ebx, %eax              # EAX = remaining bytes in MB2 structure
    cmp $8, %eax
    jb .Lmb2_tag21_missing
    mov 4(%ebx), %ecx           # ECX = tag->size
    cmp $8, %ecx
    jb .Lmb2_tag21_missing
    cmp %eax, %ecx              # Validate tag->size against end of MB2 structure
    ja .Lmb2_tag21_missing
    mov (%ebx), %eax            # EAX = tag->type
    test %eax, %eax             # MB2_TAG_END (0)
    jz .Lmb2_tag21_missing
    cmp $21, %eax               # MB2_TAG_LOAD_BASE_ADDR (21)
    jne .Lmb2_tag_next
    cmp $12, %ecx               # Tag 21 requires >= 12 bytes (already <= remaining)
    jb .Lmb2_tag21_missing
    mov 8(%ebx), %edx           # actual physical load_base_addr
    sub $_kernel_phys_start, %edx
    mov $1, %ebx                # EBX = 1 (Tag 21 found & validated)
    jmp .Lmb2_reloc_done
.Lmb2_tag_next:
    add $7, %ecx
    jc .Lmb2_tag21_missing
    and $~7, %ecx
    jz .Lmb2_tag21_missing
    mov %ebp, %eax
    sub %ebx, %eax              # remaining bytes
    cmp %eax, %ecx
    ja .Lmb2_tag21_missing
    add %ecx, %ebx
    jmp .Lmb2_tag_loop
.Lmb2_tag21_missing:
    xor %ebx, %ebx              # EBX = 0 (Tag 21 absent or invalid)
.Lmb2_reloc_done:

    # Point ESP at the relocated boot stack (bounded to < 2 GiB before probing EIP),
    # then compute true runtime EIP delta and compare against Multiboot2 Tag 21.
    mov $boot_stack_top, %esp
    cmp $0x7F000000, %edx
    jae .Lskip_esp_delta
    add %edx, %esp
.Lskip_esp_delta:
    call .Lget_eip
.Lget_eip:
    pop %eax
    sub $.Lget_eip, %eax        # EAX = true runtime EIP delta

    test %ebx, %ebx
    jz .Lcheck_missing_tag21
    cmp %edx, %eax
    jne .Lboot_reloc_mismatch
    jmp .Lreloc_verified
.Lcheck_missing_tag21:
    test %eax, %eax
    jnz .Lboot_reloc_missing_tag21
.Lreloc_verified:
    push %eax                   # 0(%esp) = verified runtime phys_delta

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

    # Zero relocated boot page tables (PML4 + PDPT_lo + 4 PD_lo + PDPT_hi + PD_hi = 8 pages)
    push %edi
    mov 4(%esp), %edx           # EDX = phys_delta
    lea boot_pml4(%edx), %edi
    xor %eax, %eax
    mov $(8 * 1024), %ecx
    cld
    rep stosl
    pop %edi

    mov (%esp), %edx            # EDX = phys_delta

    # PML4[0] -> (boot_pdpt_lo + delta) | P | RW (identity map 0..4 GiB)
    lea boot_pml4(%edx), %ebx
    lea boot_pdpt_lo(%edx), %eax
    or $0x03, %eax
    mov %eax, (%ebx)

    # PML4[511] -> (boot_pdpt_hi + delta) | P | RW (higher half 0xFFFFFFFF80000000..)
    lea boot_pdpt_hi(%edx), %eax
    or $0x03, %eax
    mov %eax, (511 * 8)(%ebx)

    # PDPT_lo[0..3] -> (boot_pd_lo[0..3] + delta) | P | RW
    lea boot_pd_lo(%edx), %eax
    or $0x03, %eax
    lea boot_pdpt_lo(%edx), %ebx
    mov $4, %ecx
1:
    mov %eax, (%ebx)
    add $4096, %eax
    add $8, %ebx
    loop 1b

    # Populate 2048 x 2 MiB identity pages in boot_pd_lo (phys 0 .. 4 GiB)
    lea boot_pd_lo(%edx), %ebx
    mov $0x00000083, %eax      # Present | Writable | PS (2 MiB)
    mov $2048, %ecx
2:
    mov %eax, (%ebx)
    movl $0, 4(%ebx)
    add $0x00200000, %eax
    add $8, %ebx
    loop 2b

    # PDPT_hi[510] -> (boot_pd_hi + delta) | P | RW (0xFFFFFFFF80000000 .. 0xFFFFFFFFBFFFFFFF)
    lea boot_pd_hi(%edx), %eax
    or $0x03, %eax
    lea boot_pdpt_hi(%edx), %ebx
    mov %eax, (510 * 8)(%ebx)

    # Populate 512 x 2 MiB pages in boot_pd_hi mapping:
    #   0xFFFFFFFF80000000 + i*2MiB -> phys_delta + i*2MiB
    # so higher-half kernel VMA (0xFFFFFFFF80200000..) maps to actual_load_base.
    lea boot_pd_hi(%edx), %ebx
    mov %edx, %eax             # low 32 bits of phys base = phys_delta
    or $0x00000083, %eax       # Present | Writable | PS (2 MiB)
    xor %edx, %edx             # high 32 bits = 0
    mov $512, %ecx
3:
    mov %eax, (%ebx)
    mov %edx, 4(%ebx)
    add $0x00200000, %eax
    adc $0, %edx
    add $8, %ebx
    loop 3b

    # Enable PAE only (CR4.PAE = bit 5), clearing any stray firmware/bootloader bits
    mov $(1 << 5), %eax
    mov %eax, %cr4

    # Load relocated PML4 physical address into CR3
    mov (%esp), %edx
    lea boot_pml4(%edx), %eax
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

    # Load relocated 64-bit GDT via a 6-byte GDTR built on the boot stack
    pop %ebx                   # EBX = runtime phys_delta (carried to 64-bit mode)
    lea gdt64_low(%ebx), %eax
    sub $8, %esp
    movw $(gdt64_low_end - gdt64_low - 1), (%esp)
    movl %eax, 2(%esp)
    lgdt (%esp)
    add $8, %esp

    # Indirect far jump to 64-bit CS=0x08 at relocated long_mode_low
    lea long_mode_low(%ebx), %eax
    pushl $0x08
    pushl %eax
    lret

.Lboot_reloc_missing_tag21:
    lea boot_err_missing_tag21(%eax), %esi
    jmp .Lboot_fatal_com1

.Lboot_reloc_mismatch:
    lea boot_err_delta_mismatch(%eax), %esi
    jmp .Lboot_fatal_com1

no_long_mode:
    mov (%esp), %eax
    lea boot_err_no_long_mode(%eax), %esi

.Lboot_fatal_com1:
    # Minimal stack-free COM1 (0x3F8) init + print + halt in 32-bit mode
    mov $0x3F9, %dx
    xor %al, %al
    out %al, %dx                # IER = 0
    mov $0x3FB, %dx
    mov $0x80, %al
    out %al, %dx                # LCR = DLAB
    mov $0x3F8, %dx
    mov $0x03, %al
    out %al, %dx                # DLL = 3 (38400 baud)
    mov $0x3F9, %dx
    xor %al, %al
    out %al, %dx                # DLM = 0
    mov $0x3FB, %dx
    mov $0x03, %al
    out %al, %dx                # LCR = 8N1
    mov $0x3FA, %dx
    mov $0xC7, %al
    out %al, %dx                # FCR = FIFO enable
    mov $0x3FC, %dx
    mov $0x0B, %al
    out %al, %dx                # MCR = DTR|RTS|OUT2
.Lboot_puts_loop:
    mov (%esi), %bl
    test %bl, %bl
    jz .Lboot_halt_forever
    mov $50000, %ecx
.Lboot_tx_wait:
    mov $0x3FD, %dx
    in %dx, %al
    test $0x20, %al
    jnz .Lboot_tx_send
    dec %ecx
    jnz .Lboot_tx_wait
.Lboot_tx_send:
    mov $0x3F8, %dx
    mov %bl, %al
    out %al, %dx
    inc %esi
    jmp .Lboot_puts_loop
.Lboot_halt_forever:
    cli
    hlt
    jmp .Lboot_halt_forever

.code64
long_mode_low:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    # Zero-extend 32-bit phys_delta into %r12 before jumping to higher half
    movl %ebx, %r12d

    # Jump to higher-half kernel at 0xFFFFFFFF802xxxxx
    movabs $long_mode_high, %rax
    jmp *%rax

# ================= Higher-Half 64-bit Kernel Sections =================
.section .data
.align 16
.global gdt64_high
gdt64_high:
    .quad 0                    # 0x00: Null
    .quad 0x00AF9A000000FFFF   # 0x08: 64-bit Kernel Code (DPL=0, L=1)
    .quad 0x00CF92000000FFFF   # 0x10: 64-bit Kernel Data (DPL=0)
    .quad 0x00CFF2000000FFFF   # 0x18: User Data (DPL=3 -> sel 0x1B, STAR+8)
    .quad 0x00AFFA000000FFFF   # 0x20: 64-bit User Code (DPL=3, L=1 -> sel 0x23, STAR+16)
    .quad 0                    # 0x28: 64-bit TSS low qword (filled by tss_init)
    .quad 0                    # 0x30: 64-bit TSS high qword (filled by tss_init)
gdt64_high_end:

.global gdt64_high_ptr
gdt64_high_ptr:
    .word gdt64_high_end - gdt64_high - 1
    .quad gdt64_high

.global g_boot_long_mode_ok
.global g_boot_efer_lo
.global g_boot_nx_ok
.global g_kernel_phys_delta
.global g_syscall_iretq_fallbacks
g_boot_long_mode_ok:
    .long 0
g_boot_efer_lo:
    .long 0
g_boot_nx_ok:
    .long 0
.align 8
g_kernel_phys_delta:
    .quad 0
g_syscall_iretq_fallbacks:
    .quad 0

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

    # Record physical relocation delta, CPUID NX support flag, and IA32_EFER
    movq %r12, g_kernel_phys_delta(%rip)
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

# --- Hardware SMP context switch (SysV x86_64 ABI) ---
# void context_switch_smp(uintptr_t **old_rsp, uintptr_t *new_rsp, int32_t *old_on_cpu);
# Saves callee-saved registers (rbx, rbp, r12-r15) on prev's kernel stack,
# stores prev->rsp, switches RSP to next->rsp, and ONLY AFTER leaving prev's
# stack clears *old_on_cpu = 0 (release store under x86 TSO) so another CPU
# cannot touch prev's stack, FPU buffer, or address space until we are off it.
.global context_switch_smp
.type context_switch_smp, @function
context_switch_smp:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    testq %rdx, %rdx
    jz 1f
    movl $0, (%rdx)
1:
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

# --- SMAP Boot-Patching Macros & Exception Fixup Table ---
# Every stac/clac site in the kernel is emitted through these macros and registered
# in .smap_patch (in .rodata). When CPUID lacks SMAP, cpu_security_init() patches
# all sites to 3-byte NOPs (0x90 0x90 0x90) once at boot before W^X locks .text.
.macro STAC_SITE
900:
    .byte 0x0F, 0x01, 0xCB     # stac
.pushsection .smap_patch, "a"
    .quad 900b
.popsection
.endm

.macro CLAC_SITE
901:
    .byte 0x0F, 0x01, 0xCA     # clac
.pushsection .smap_patch, "a"
    .quad 901b
.popsection
.endm

.macro EX_TABLE_ENTRY fault_label, fixup_label
.pushsection .ex_table, "a"
    .quad \fault_label
    .quad \fixup_label
.popsection
.endm

# int copy_user_raw_asm(void *dst, const void *src, size_t len);
# Single SMAP-bracketed user memory copy path with exception fixup recovery.
# Caller validates user address range/overflow before invoking.
# Returns 0 on success, -14 (-DIMON_EFAULT) on page/protection fault.
.global copy_user_raw_asm
.type copy_user_raw_asm, @function
copy_user_raw_asm:
    movq %rdx, %rcx
    testq %rcx, %rcx
    jz .Lcur_ok
    cld
    STAC_SITE
.Lcur_copy:
    rep movsb
    CLAC_SITE
.Lcur_ok:
    xorl %eax, %eax
    retq
.Lcur_fault:
    CLAC_SITE
    movq $-14, %rax
    retq
EX_TABLE_ENTRY .Lcur_copy, .Lcur_fault

# --- Ring 3 Entry & Fast Syscall (syscall/sysret + CVE-2012-0217 iretq fallback) ---
.extern syscall_c_dispatch
.extern user_iretq_fault_c_handler

# void enter_usermode_trampoline(uint64_t entry_rip, uint64_t user_rsp);
# Drops into Ring 3 (CS=0x23, SS=0x1B, RFLAGS=0x202) with all GPRs zeroed and GS swapped.
.global enter_usermode_trampoline
.type enter_usermode_trampoline, @function
enter_usermode_trampoline:
    cli
    mov $0x1B, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs

    pushq $0x1B                # SS = User Data (0x18 | RPL 3)
    pushq %rsi                 # RSP = initial user stack pointer
    pushq $0x202               # RFLAGS = IF=1 | bit1 (AC=0, IOPL=0)
    pushq $0x23                # CS = User Code 64 (0x20 | RPL 3)
    pushq %rdi                 # RIP = user entry point

    xorq %rax, %rax
    xorq %rbx, %rbx
    xorq %rcx, %rcx
    xorq %rdx, %rdx
    xorq %rsi, %rsi
    xorq %rdi, %rdi
    xorq %rbp, %rbp
    xorq %r8,  %r8
    xorq %r9,  %r9
    xorq %r10, %r10
    xorq %r11, %r11
    xorq %r12, %r12
    xorq %r13, %r13
    xorq %r14, %r14
    xorq %r15, %r15

    swapgs                     # GS_BASE -> user (0), KERNEL_GS_BASE -> &g_cpu0
    iretq

.global syscall_entry
.type syscall_entry, @function
syscall_entry:
    # FMASK cleared TF, IF, DF, AC atomically before jumping here.
    swapgs                     # GS_BASE = &g_cpus[cpu], KERNEL_GS_BASE = user GS
    movq %rsp, %gs:16          # CpuLocal.user_rsp = user RSP
    movq %gs:8, %rsp           # RSP = current thread kernel stack top (16-byte aligned)

    # Push 18 qwords (144 bytes, 16-byte aligned) matching struct syscall_frame.
    # The top 5 qwords form a ready-to-use Ring 3 iretq frame for CVE-2012-0217 fallback.
    pushq $0x1B                # 136(%rsp): ss (User Data)
    pushq %gs:16               # 128(%rsp): user_rsp
    pushq %r11                 # 120(%rsp): rflags (saved by syscall)
    pushq $0x23                # 112(%rsp): cs (User Code 64)
    pushq %rcx                 # 104(%rsp): rip (saved by syscall)
    pushq %rax                 #  96(%rsp): rax (syscall nr / return value)
    pushq %rbx                 #  88(%rsp): rbx
    pushq %rdx                 #  80(%rsp): rdx (arg3)
    pushq %rsi                 #  72(%rsp): rsi (arg2)
    pushq %rdi                 #  64(%rsp): rdi (arg1)
    pushq %rbp                 #  56(%rsp): rbp
    pushq %r8                  #  48(%rsp): r8  (arg5)
    pushq %r9                  #  40(%rsp): r9  (arg6)
    pushq %r10                 #  32(%rsp): r10 (arg4)
    pushq %r12                 #  24(%rsp): r12
    pushq %r13                 #  16(%rsp): r13
    pushq %r14                 #   8(%rsp): r14
    pushq %r15                 #   0(%rsp): r15

    cld
    movq %rsp, %rdi            # arg1 = struct syscall_frame *
    sti                        # enable IRQs/preemption while executing syscall handler
    call syscall_c_dispatch
    cli                        # mask IRQs before exit validation, stack restore, and swapgs

    # Sanitize user RFLAGS: preserve arithmetic/status flags + IF(bit9) + bit1, strip IOPL/TF/AC/NT/RF/VM.
    movq 120(%rsp), %r11
    andq $0x0000000000000CD5, %r11
    orq  $0x0000000000000202, %r11
    movq %r11, 120(%rsp)

    # CVE-2012-0217 mitigation: check return RIP is canonical and in lower user half ((rip >> 47) == 0).
    # Non-canonical or kernel-half return RIPs must use iretq on the kernel stack instead of sysretq.
    movq 104(%rsp), %rcx
    movq %rcx, %rax
    shrq $47, %rax
    testq %rax, %rax
    jnz .Lsyscall_use_iretq

    # Fast sysretq return path
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rbx
    popq %rax                  # syscall return value
    popq %rcx                  # canonical user RIP
    addq $8, %rsp              # skip CS slot
    popq %r11                  # sanitized user RFLAGS
    popq %rsp                  # restore user RSP
    swapgs                     # GS_BASE -> user, KERNEL_GS_BASE -> &g_cpu0
    sysretq

.Lsyscall_use_iretq:
    lock incq g_syscall_iretq_fallbacks(%rip)
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rbx
    popq %rax
    movq 0(%rsp), %rcx
    movq 16(%rsp), %r11
    swapgs
.Lsyscall_iretq:
    iretq

.Lsyscall_iretq_fault:
    # #GP on Ring 3 iretq (non-canonical return RIP): restore kernel GS and kill current user process.
    swapgs
    movq %gs:8, %rsp
    cld
    call user_iretq_fault_c_handler
    cli
9:
    hlt
    jmp 9b
EX_TABLE_ENTRY .Lsyscall_iretq, .Lsyscall_iretq_fault

# --- 64-bit Interrupt / Exception Stubs ---
.extern irq0_c_handler
.extern irq1_c_handler
.extern irq12_c_handler
.extern irq14_c_handler
.extern irq15_c_handler
.extern lapic_timer_c_handler
.extern lapic_spurious_c_handler
.extern ipi_ping_c_handler
.extern ipi_tlb_c_handler
.extern ipi_resched_c_handler
.extern default_pic_master_c_handler
.extern default_pic_slave_c_handler
.extern default_isr_c_handler
.extern exception_c_handler
.extern user_check_pending_kill_on_iret
.extern user_kill_exception_c_locked

# Switch off any IST stack (e.g. IST3 on Ring 3 #DB) onto the thread's own
# private 16-byte aligned kernel stack before logging and terminating the process.
.global user_kill_on_kstack
.type user_kill_on_kstack, @function
user_kill_on_kstack:
    # rdi = thread kstack_top (16-byte aligned)
    # rsi = vector, rdx = err_code, rcx = rip, r8 = cr2
    cli
    movq %rdi, %rsp
    xorq %rbp, %rbp
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8,  %rcx
    cld
    call user_kill_exception_c_locked
9:
    cli
    hlt
    jmp 9b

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

.macro ISR_PARANOID_NOERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushq $0
    pushq $\num
    jmp isr_paranoid_common_stub
.endm

.macro ISR_PARANOID_ERR num
.global isr\num\()_stub
.type isr\num\()_stub, @function
isr\num\()_stub:
    pushq $\num
    jmp isr_paranoid_common_stub
.endm

ISR_NOERR          0
ISR_PARANOID_NOERR 1           # #DB -> IST3 (paranoid GS)
ISR_PARANOID_NOERR 2           # NMI -> IST2 (paranoid GS)
ISR_NOERR          3
ISR_NOERR          4
ISR_NOERR          5
ISR_NOERR          6
ISR_NOERR          7
ISR_PARANOID_ERR   8           # #DF -> IST1 (paranoid GS)
ISR_NOERR          9
ISR_ERR            10
ISR_ERR            11
ISR_ERR            12
ISR_ERR            13
ISR_ERR            14
ISR_NOERR          15
ISR_NOERR          16
ISR_ERR            17
ISR_PARANOID_NOERR 18          # #MC -> IST4 (paranoid GS)
ISR_NOERR          19
ISR_NOERR          20
ISR_ERR            21
ISR_NOERR          22
ISR_NOERR          23
ISR_NOERR          24
ISR_NOERR          25
ISR_NOERR          26
ISR_NOERR          27
ISR_NOERR          28
ISR_ERR            29
ISR_ERR            30
ISR_NOERR          31

# Paranoid IST entry for #DB (1), NMI (2), #DF (8), and #MC (18).
# These vectors can preempt any instruction on any CPU, including the narrow
# syscall/sysret swapgs windows where CS & 3 == 0 while IA32_GS_BASE holds user GS.
# Never trust CS: compare live IA32_GS_BASE against the expected CpuLocal * stored
# at 176(%rsp) (top of this CPU's IST stack), establish kernel GS safely, and
# restore the exact prior GS state on exit.
#
# S0.5 Nested NMI invariant (IST2):
#   On vector 2 (NMI), neither this stub nor exception_c_handler() may ever fault
#   (#PF/#GP/#DB/#BP), acquire locks, touch UART, invoke ex_table fixups, or execute
#   iretq before returning from exception_c_handler(). Executing iretq early unblocks
#   NMIs in hardware and lets a second NMI overwrite the live IST2 stack frame.
#   Every instruction below accesses only mapped IST2 stack slots and canonical MSRs.
isr_paranoid_common_stub:
    PUSH_ALL_GPRS
    movl $0xC0000101, %ecx     # MSR_IA32_GS_BASE
    rdmsr
    shlq $32, %rdx
    orq  %rdx, %rax            # RAX = live IA32_GS_BASE
    movq 176(%rsp), %r13       # R13 = expected kernel CpuLocal * at IST top
    xorl %ebx, %ebx            # RBX = exit restore mode: 0=none, 1=swapgs, 2=wrmsr(r12)
    cmpq %r13, %rax
    je .Lparanoid_gs_ready

    movq %rax, %r12            # R12 = saved prior GS_BASE (in case fallback needed)
    swapgs
    movl $0xC0000101, %ecx
    rdmsr
    shlq $32, %rdx
    orq  %rdx, %rax
    cmpq %r13, %rax
    je .Lparanoid_did_swapgs

    # Defensive fallback: restore KERNEL_GS_BASE via swapgs, force GS_BASE = expected,
    # and restore original GS_BASE (%r12) via wrmsr on exit.
    swapgs
    movq %r13, %rax
    movq %r13, %rdx
    shrq $32, %rdx
    movl $0xC0000101, %ecx
    wrmsr
    movl $2, %ebx
    jmp .Lparanoid_gs_ready

.Lparanoid_did_swapgs:
    movl $1, %ebx

.Lparanoid_gs_ready:
    cld
    CLAC_SITE
    movq %rsp, %rdi
    call exception_c_handler

    cmpl $1, %ebx
    je .Lparanoid_exit_swapgs
    cmpl $2, %ebx
    je .Lparanoid_exit_wrmsr
    POP_ALL_GPRS
    addq $16, %rsp
    iretq

.Lparanoid_exit_swapgs:
    POP_ALL_GPRS
    swapgs
    addq $16, %rsp
    iretq

.Lparanoid_exit_wrmsr:
    movq %r12, %rax
    movq %r12, %rdx
    shrq $32, %rdx
    movl $0xC0000101, %ecx
    wrmsr
    POP_ALL_GPRS
    addq $16, %rsp
    iretq

isr_common_stub:
    testb $3, 24(%rsp)         # Did exception arrive from Ring 3?
    jz 1f
    swapgs
1:
    PUSH_ALL_GPRS
    cld
    CLAC_SITE
    movq %rsp, %rdi
    call exception_c_handler
    # Deferred kill check on return to Ring 3 (never on NMI vector 2).
    cmpq $2, 120(%rsp)
    je 3f
    testb $3, 144(%rsp)
    jz 3f
    call user_check_pending_kill_on_iret
3:
    POP_ALL_GPRS
    testb $3, 24(%rsp)         # Returning to Ring 3?
    jz 2f
    swapgs
2:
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
.macro IRQ_STUB name, handler
.global \name
.type \name, @function
\name:
    testb $3, 8(%rsp)          # Did IRQ interrupt Ring 3?
    jz 1f
    swapgs
1:
    PUSH_ALL_GPRS
    cld
    CLAC_SITE
    call \handler
    # Deferred kill check on interrupt return to Ring 3.
    testb $3, 128(%rsp)
    jz 3f
    call user_check_pending_kill_on_iret
3:
    POP_ALL_GPRS
    testb $3, 8(%rsp)          # Returning to Ring 3?
    jz 2f
    swapgs
2:
    iretq
.endm

IRQ_STUB irq0_stub, irq0_c_handler
IRQ_STUB irq1_stub, irq1_c_handler
IRQ_STUB irq12_stub, irq12_c_handler
IRQ_STUB irq14_stub, irq14_c_handler
IRQ_STUB irq15_stub, irq15_c_handler
IRQ_STUB lapic_timer_stub, lapic_timer_c_handler
IRQ_STUB lapic_spurious_stub, lapic_spurious_c_handler
IRQ_STUB ipi_ping_stub, ipi_ping_c_handler
IRQ_STUB ipi_tlb_stub, ipi_tlb_c_handler
IRQ_STUB ipi_resched_stub, ipi_resched_c_handler
IRQ_STUB default_pic_master_stub, default_pic_master_c_handler
IRQ_STUB default_pic_slave_stub, default_pic_slave_c_handler
IRQ_STUB default_isr_stub, default_isr_c_handler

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
