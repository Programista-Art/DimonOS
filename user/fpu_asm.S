# Dimon OS Phase 1D User-Mode FPU / SSE / AVX Verification Helpers
# Pure assembly routines so compiler codegen can never clobber tested
# x87 (ST0..ST7), SSE (XMM0..XMM15), AVX (YMM0..YMM15), or MXCSR state
# across DIMON_SYS_YIELD context switches or at process entry/exit.

.section .text

# Struct offsets for struct fpu_work_args (checked by _Static_assert in fpu_worker.c):
#   0   : uint64_t in_x87[8]    (64 B)
#   64  : uint64_t out_x87[8]   (64 B)
#   128 : uint8_t  in_vec[512]  (512 B, 32-byte aligned)
#   640 : uint8_t  out_vec[512] (512 B, 32-byte aligned)
#   1152: uint32_t in_mxcsr
#   1156: uint32_t out_mxcsr
#   1160: uint64_t iters

# void fpu_exercise_sse(struct fpu_work_args *args);
.global fpu_exercise_sse
.type fpu_exercise_sse, @function
fpu_exercise_sse:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    movq %rdi, %r12

    fninit
    fldl 56(%r12)
    fldl 48(%r12)
    fldl 40(%r12)
    fldl 32(%r12)
    fldl 24(%r12)
    fldl 16(%r12)
    fldl  8(%r12)
    fldl  0(%r12)

    movdqu 128(%r12), %xmm0
    movdqu 144(%r12), %xmm1
    movdqu 160(%r12), %xmm2
    movdqu 176(%r12), %xmm3
    movdqu 192(%r12), %xmm4
    movdqu 208(%r12), %xmm5
    movdqu 224(%r12), %xmm6
    movdqu 240(%r12), %xmm7
    movdqu 256(%r12), %xmm8
    movdqu 272(%r12), %xmm9
    movdqu 288(%r12), %xmm10
    movdqu 304(%r12), %xmm11
    movdqu 320(%r12), %xmm12
    movdqu 336(%r12), %xmm13
    movdqu 352(%r12), %xmm14
    movdqu 368(%r12), %xmm15

    ldmxcsr 1152(%r12)

    movq 1160(%r12), %r13
.Lsse_loop:
    movq $2, %rax               # DIMON_SYS_YIELD
    syscall
    movq $6000, %rbx
.Lsse_spin:
    pause
    decq %rbx
    jnz .Lsse_spin
    decq %r13
    jnz .Lsse_loop

    stmxcsr 1156(%r12)

    movdqu %xmm0,  640(%r12)
    movdqu %xmm1,  656(%r12)
    movdqu %xmm2,  672(%r12)
    movdqu %xmm3,  688(%r12)
    movdqu %xmm4,  704(%r12)
    movdqu %xmm5,  720(%r12)
    movdqu %xmm6,  736(%r12)
    movdqu %xmm7,  752(%r12)
    movdqu %xmm8,  768(%r12)
    movdqu %xmm9,  784(%r12)
    movdqu %xmm10, 800(%r12)
    movdqu %xmm11, 816(%r12)
    movdqu %xmm12, 832(%r12)
    movdqu %xmm13, 848(%r12)
    movdqu %xmm14, 864(%r12)
    movdqu %xmm15, 880(%r12)

    fstpl  64(%r12)
    fstpl  72(%r12)
    fstpl  80(%r12)
    fstpl  88(%r12)
    fstpl  96(%r12)
    fstpl 104(%r12)
    fstpl 112(%r12)
    fstpl 120(%r12)

    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq

# void fpu_exercise_avx(struct fpu_work_args *args);
.global fpu_exercise_avx
.type fpu_exercise_avx, @function
fpu_exercise_avx:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    movq %rdi, %r12

    fninit
    fldl 56(%r12)
    fldl 48(%r12)
    fldl 40(%r12)
    fldl 32(%r12)
    fldl 24(%r12)
    fldl 16(%r12)
    fldl  8(%r12)
    fldl  0(%r12)

    vmovdqu 128(%r12), %ymm0
    vmovdqu 160(%r12), %ymm1
    vmovdqu 192(%r12), %ymm2
    vmovdqu 224(%r12), %ymm3
    vmovdqu 256(%r12), %ymm4
    vmovdqu 288(%r12), %ymm5
    vmovdqu 320(%r12), %ymm6
    vmovdqu 352(%r12), %ymm7
    vmovdqu 384(%r12), %ymm8
    vmovdqu 416(%r12), %ymm9
    vmovdqu 448(%r12), %ymm10
    vmovdqu 480(%r12), %ymm11
    vmovdqu 512(%r12), %ymm12
    vmovdqu 544(%r12), %ymm13
    vmovdqu 576(%r12), %ymm14
    vmovdqu 608(%r12), %ymm15

    ldmxcsr 1152(%r12)

    movq 1160(%r12), %r13
.Lavx_loop:
    movq $2, %rax               # DIMON_SYS_YIELD
    syscall
    movq $6000, %rbx
.Lavx_spin:
    pause
    decq %rbx
    jnz .Lavx_spin
    decq %r13
    jnz .Lavx_loop

    stmxcsr 1156(%r12)

    vmovdqu %ymm0,   640(%r12)
    vmovdqu %ymm1,   672(%r12)
    vmovdqu %ymm2,   704(%r12)
    vmovdqu %ymm3,   736(%r12)
    vmovdqu %ymm4,   768(%r12)
    vmovdqu %ymm5,   800(%r12)
    vmovdqu %ymm6,   832(%r12)
    vmovdqu %ymm7,   864(%r12)
    vmovdqu %ymm8,   896(%r12)
    vmovdqu %ymm9,   928(%r12)
    vmovdqu %ymm10,  960(%r12)
    vmovdqu %ymm11,  992(%r12)
    vmovdqu %ymm12, 1024(%r12)
    vmovdqu %ymm13, 1056(%r12)
    vmovdqu %ymm14, 1088(%r12)
    vmovdqu %ymm15, 1120(%r12)
    vzeroupper

    fstpl  64(%r12)
    fstpl  72(%r12)
    fstpl  80(%r12)
    fstpl  88(%r12)
    fstpl  96(%r12)
    fstpl 104(%r12)
    fstpl 112(%r12)
    fstpl 120(%r12)

    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq

# void fpu_poison_and_exit(const struct fpu_work_args *args, int use_avx, int64_t code);
# Deliberately leaves all x87, SSE/AVX registers, and MXCSR dirty at DIMON_SYS_EXIT
# so the next newly-spawned process (FPUCLEAN.ELF) proves hardware/kernel scrubbing.
.global fpu_poison_and_exit
.type fpu_poison_and_exit, @function
fpu_poison_and_exit:
    movq %rdi, %r12
    movq %rdx, %r13

    fninit
    fldl 56(%r12)
    fldl 48(%r12)
    fldl 40(%r12)
    fldl 32(%r12)
    fldl 24(%r12)
    fldl 16(%r12)
    fldl  8(%r12)
    fldl  0(%r12)

    testl %esi, %esi
    jz .Lpoison_sse

    vmovdqu 128(%r12), %ymm0
    vmovdqu 160(%r12), %ymm1
    vmovdqu 192(%r12), %ymm2
    vmovdqu 224(%r12), %ymm3
    vmovdqu 256(%r12), %ymm4
    vmovdqu 288(%r12), %ymm5
    vmovdqu 320(%r12), %ymm6
    vmovdqu 352(%r12), %ymm7
    vmovdqu 384(%r12), %ymm8
    vmovdqu 416(%r12), %ymm9
    vmovdqu 448(%r12), %ymm10
    vmovdqu 480(%r12), %ymm11
    vmovdqu 512(%r12), %ymm12
    vmovdqu 544(%r12), %ymm13
    vmovdqu 576(%r12), %ymm14
    vmovdqu 608(%r12), %ymm15
    jmp .Lpoison_go

.Lpoison_sse:
    movdqu 128(%r12), %xmm0
    movdqu 144(%r12), %xmm1
    movdqu 160(%r12), %xmm2
    movdqu 176(%r12), %xmm3
    movdqu 192(%r12), %xmm4
    movdqu 208(%r12), %xmm5
    movdqu 224(%r12), %xmm6
    movdqu 240(%r12), %xmm7
    movdqu 256(%r12), %xmm8
    movdqu 272(%r12), %xmm9
    movdqu 288(%r12), %xmm10
    movdqu 304(%r12), %xmm11
    movdqu 320(%r12), %xmm12
    movdqu 336(%r12), %xmm13
    movdqu 352(%r12), %xmm14
    movdqu 368(%r12), %xmm15

.Lpoison_go:
    ldmxcsr 1152(%r12)
    movq %r13, %rdi             # exit code
    xorl %eax, %eax             # DIMON_SYS_EXIT (0)
    syscall
    ud2

# Struct offsets for struct fpu_clean_snap (checked by _Static_assert in fpu_clean.c):
#   0   : uint8_t  fx[512]    (FXSAVE64 image, 64-byte aligned)
#   512 : uint8_t  ymm[512]   (YMM0..YMM15 when AVX enabled, 32-byte aligned)
#   1024: uint8_t  fnenv[28]  (32-bit protected-mode FNSTENV image, FTW at 1032)
#   1052: uint32_t has_avx    (1 if CPUID OSXSAVE+AVX & XCR0[2:1]==3, else 0)

# void fpu_capture_initial_state(struct fpu_clean_snap *snap);
.global fpu_capture_initial_state
.type fpu_capture_initial_state, @function
fpu_capture_initial_state:
    pushq %rbx
    pushq %r12
    movq %rdi, %r12

    # Capture complete legacy x87 + SSE state without altering any register.
    fxsave64 0(%r12)

    # Detect runtime OSXSAVE + AVX + XCR0[2:1] using integer-only CPUID/XGETBV.
    xorl %eax, %eax
    cpuid
    cmpl $1, %eax
    jb .Lcap_no_avx

    movl $1, %eax
    cpuid
    movl %ecx, %eax
    andl $0x18000000, %eax      # bit 27 (OSXSAVE) | bit 28 (AVX)
    cmpl $0x18000000, %eax
    jne .Lcap_no_avx

    xorl %ecx, %ecx
    xgetbv
    andl $0x6, %eax             # XCR0.SSE (bit 1) | XCR0.AVX (bit 2)
    cmpl $0x6, %eax
    jne .Lcap_no_avx

    movl $1, 1052(%r12)
    vmovdqu %ymm0,  512(%r12)
    vmovdqu %ymm1,  544(%r12)
    vmovdqu %ymm2,  576(%r12)
    vmovdqu %ymm3,  608(%r12)
    vmovdqu %ymm4,  640(%r12)
    vmovdqu %ymm5,  672(%r12)
    vmovdqu %ymm6,  704(%r12)
    vmovdqu %ymm7,  736(%r12)
    vmovdqu %ymm8,  768(%r12)
    vmovdqu %ymm9,  800(%r12)
    vmovdqu %ymm10, 832(%r12)
    vmovdqu %ymm11, 864(%r12)
    vmovdqu %ymm12, 896(%r12)
    vmovdqu %ymm13, 928(%r12)
    vmovdqu %ymm14, 960(%r12)
    vmovdqu %ymm15, 992(%r12)
    vzeroupper
    jmp .Lcap_env

.Lcap_no_avx:
    movl $0, 1052(%r12)

.Lcap_env:
    fnstenv 1024(%r12)

    popq %r12
    popq %rbx
    retq

.section .note.GNU-stack,"",@progbits
