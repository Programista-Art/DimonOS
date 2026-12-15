# Application Processor (AP) Real-Mode -> Protected-Mode -> Long-Mode Trampoline
# Copied by the BSP to a permanently reserved 4 KiB page below 1 MiB.
# Executed in 16-bit real mode upon SIPI (CS = vector << 8, IP = 0).

.section .rodata
.align 16
.global ap_trampoline_start
.global ap_trampoline_end
.global ap_trampoline_pm32
.global ap_trampoline_lm64
.global ap_trampoline_gdt
.global ap_trampoline_gdt_ptr
.global ap_trampoline_pm32_ptr
.global ap_trampoline_lm64_ptr
.global ap_trampoline_data

ap_trampoline_start:
.code16
    cli
    cld
    movw %cs, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    # EDI = physical base address of this trampoline page = (CS << 4)
    movzwl %ax, %edi
    shll $4, %edi

    # Load 32-bit linear GDT pointer pre-populated by BSP for this page
    lgdtl (ap_trampoline_gdt_ptr - ap_trampoline_start)

    # Enable Protected Mode (CR0.PE = bit 0)
    movl %cr0, %eax
    orl  $1, %eax
    movl %eax, %cr0

    # Indirect 32-bit far jump to CS=0x08, EIP=(tramp_phys + pm32_off)
    ljmpl *(ap_trampoline_pm32_ptr - ap_trampoline_start)

.code32
.align 16
ap_trampoline_pm32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss

    # Verify Long Mode (EDX[29]) and NX/XD (EDX[20]) before enabling EFER.LME|NXE.
    # Note: cpuid clobbers EAX/EBX/ECX/EDX; EDI preserves tramp_phys.
    movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb .Lap_pm32_halt
    movl $0x80000001, %eax
    cpuid
    testl $(1 << 29), %edx
    jz .Lap_pm32_halt
    testl $(1 << 20), %edx
    jz .Lap_pm32_halt

    # ESI = tramp_phys + (ap_trampoline_data - ap_trampoline_start)
    leal (ap_trampoline_data - ap_trampoline_start)(%edi), %esi

    # Enable PAE only (CR4.PAE = bit 5)
    movl $(1 << 5), %eax
    movl %eax, %cr4

    # Load temporary trampoline PML4 physical address (< 4 GiB) into CR3
    movl 0(%esi), %eax          # ApTrampolineData.temp_cr3 (low 32 bits)
    movl %eax, %cr3

    # Enable IA32_EFER.LME (bit 8) and IA32_EFER.NXE (bit 11) BEFORE paging!
    # Master kernel page tables use PTE_NX, so NXE must be set before CR0.PG=1.
    movl $0xC0000080, %ecx
    rdmsr
    orl  $((1 << 8) | (1 << 11)), %eax
    wrmsr

    # Enable PG (31), WP (16), NE (5), ET (4), MP (1), PE (0); clear EM/TS/NW/CD.
    movl $0x80010033, %eax
    movl %eax, %cr0

    # Far jump into 64-bit long mode at CS=0x18, RIP=(tramp_phys + lm64_off)
    ljmpl *(ap_trampoline_lm64_ptr - ap_trampoline_start)(%edi)

.Lap_pm32_halt:
    cli
    hlt
    jmp .Lap_pm32_halt

.code64
.align 16
ap_trampoline_lm64:
    movw $0x20, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss

    # Read-only access to ApTrampolineData (identity page is mapped strictly R-X!).
    movl %esi, %esi             # Zero-extend 32-bit ESI to 64-bit RSI
    movq 8(%rsi),  %r8          # R8  = kernel_cr3
    movq 32(%rsi), %rax         # RAX = entry_vma (&ap_entry64)
    movq 40(%rsi), %r9          # R9  = attempt_token snapshot
    movq 48(%rsi), %r10         # R10 = hhdm_data_va (writable HHDM VA of ApTrampolineData)
    jmpq *%rax

.align 16
ap_trampoline_gdt:
    .quad 0x0000000000000000    # 0x00: Null
    .quad 0x00CF9B000000FFFF    # 0x08: 32-bit Code (Accessed=1 -> no GDT writes!)
    .quad 0x00CF93000000FFFF    # 0x10: 32-bit Data (Accessed=1)
    .quad 0x00AF9B000000FFFF    # 0x18: 64-bit Code (Accessed=1)
    .quad 0x00CF93000000FFFF    # 0x20: 64-bit Data (Accessed=1)
ap_trampoline_gdt_end:

.align 8
ap_trampoline_gdt_ptr:
    .word ap_trampoline_gdt_end - ap_trampoline_gdt - 1
    .long 0                     # Populated by BSP: tramp_phys + gdt_off

.align 8
ap_trampoline_pm32_ptr:
    .long 0                     # Populated by BSP: tramp_phys + pm32_off
    .word 0x08

.align 8
ap_trampoline_lm64_ptr:
    .long 0                     # Populated by BSP: tramp_phys + lm64_off
    .word 0x18

.align 16
ap_trampoline_data:
    .skip 64                    # ApTrampolineData (64 bytes)
ap_trampoline_end:

# Higher-half 64-bit AP entry point (in normal kernel .text)
.section .text
.code64
.extern ap_main_c
.global ap_entry64
.type ap_entry64, @function
ap_entry64:
    # Immediately switch from temporary trampoline PML4 to master kernel PML4
    # (kernel PML4[0] is permanently unmapped).
    movq %r8, %cr3

    # Reject inactive attempt (token == 0 -> BSP timed out or finished).
    testq %r9, %r9
    jz .Lap_halt_forever

    # Verify our hardware initial APIC ID matches ApTrampolineData.target_apic_id
    # BEFORE touching any stack or claiming the token (prevents a late AP from
    # attempt K from colliding with attempt K+1).
    movl 60(%r10), %eax         # use_x2apic
    testl %eax, %eax
    jz .Lap_id_cpuid1
    xorl %eax, %eax
    cpuid
    cmpl $0x0B, %eax
    jb .Lap_id_cpuid1
    movl $0x0B, %eax
    xorl %ecx, %ecx
    cpuid
    testw %bx, %bx              # Intel SDM: leaf 0x0B invalid if EBX[15:0] == 0
    jz .Lap_id_cpuid1
    movl %edx, %r11d            # Full 32-bit x2APIC ID
    jmp .Lap_id_check
.Lap_id_cpuid1:
    movl $1, %eax
    cpuid
    shrl $24, %ebx
    movl %ebx, %r11d            # 8-bit initial xAPIC ID
.Lap_id_check:
    cmpl 56(%r10), %r11d        # target_apic_id
    jne .Lap_halt_forever

    # Atomically claim attempt_token (replace R9 -> 0).
    # Duplicate SIPIs or late wakeups after BSP timeout fail cmpxchgq and halt.
    movq %r9, %rax
    xorq %rdx, %rdx
    lock cmpxchgq %rdx, 40(%r10)
    jne .Lap_halt_forever

    # Switch to per-AP 16-byte aligned kernel stack and enter C.
    movq 16(%r10), %rsp         # ApTrampolineData.stack_top (16-byte aligned)
    movq 24(%r10), %rdi         # arg1: CpuLocal *cpu
    movq %r9,      %rsi         # arg2: uint64_t attempt_token
    xorq %rbp, %rbp
    cld
    call ap_main_c              # Pushes 8-byte ret addr -> RSP % 16 == 8

.Lap_halt_forever:
    cli
    hlt
    jmp .Lap_halt_forever

.section .note.GNU-stack,"",@progbits
