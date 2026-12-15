# Dimon OS x86_64 Static PIE User Runtime Entry (_start)
# System V AMD64 ABI initial stack layout (16-byte aligned %rsp):
#   0(%rsp) = argc
#   8(%rsp) = argv[0], ..., NULL
#   followed by envp[0..], NULL
#   followed by auxv (uint64_t type, uint64_t val pairs, terminated by AT_NULL=0)

.section .text
.global _start
.type _start, @function
_start:
    testq $15, %rsp
    jnz .Lbad_stack_align

    xorq %rbp, %rbp

    movq 0(%rsp), %rdi            # arg1: int argc
    leaq 8(%rsp), %rsi            # arg2: char **argv

    # Advance past argv[0..argc] (NULL) and envp[0..] (NULL) to auxv.
    leaq 16(%rsp, %rdi, 8), %rdx
1:
    movq (%rdx), %rax
    addq $8, %rdx
    testq %rax, %rax
    jnz 1b
    # %rdx now points to auxv[0] (arg3: const uint64_t *auxv).

    call main

    # Pass main() return code to DIMON_SYS_EXIT (syscall 0).
    movq %rax, %rdi
    xorl %eax, %eax
    syscall
    ud2

.Lbad_stack_align:
    movq $-99, %rdi
    xorl %eax, %eax
    syscall
    ud2

.section .note.GNU-stack,"",@progbits
