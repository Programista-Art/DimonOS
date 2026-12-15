#ifndef DIMON_ARCH_X86_FPU_H
#define DIMON_ARCH_X86_FPU_H

#include <stdint.h>
#include <stddef.h>

/* Canonical initial x87/SSE control register values (Intel SDM Vol. 1). */
#define FPU_DEFAULT_FCW         0x037Fu
#define FPU_DEFAULT_MXCSR       0x00001F80u
#define FPU_FALLBACK_MXCSR_MASK 0x0000FFBFu

/* XCR0 feature bitmasks enabled by DimonOS (AVX-512 intentionally omitted in 1D). */
#define FPU_XCR0_X87            (1ULL << 0)
#define FPU_XCR0_SSE            (1ULL << 1)
#define FPU_XCR0_AVX            (1ULL << 2)

/* Save-area geometry constraints. */
#define FPU_FXSAVE_SIZE         512u
#define FPU_XSAVE_HDR_OFFSET    512u
#define FPU_XSAVE_HDR_SIZE      64u
#define FPU_MIN_XSAVE_SIZE      (FPU_XSAVE_HDR_OFFSET + FPU_XSAVE_HDR_SIZE)
#define FPU_MAX_SAVE_SIZE       4096u

/* Detect CPU FPU/SSE/XSAVE/AVX capabilities, enable CR0/CR4/XCR0 controls,
 * probe hardware MXCSR_MASK, build the canonical clean state template, and
 * set CR0.TS=1 to guard kernel threads against accidental FPU/SSE use. */
void     fpu_init(void);

/* Control CR0.TS around user-mode execution and kernel context switches. */
void     fpu_enable(void);
void     fpu_disable_for_kernel(void);

/* Save/restore 64-byte-aligned per-thread FPU/SSE/AVX state buffers (4096 B).
 * Caller must ensure CR0.TS == 0 (call fpu_enable() first) and interrupts off. */
void     fpu_save(void *area);
void     fpu_restore(const void *area);
void     fpu_restore_clean(void);

/* Pure integer memory initialization of a new process's 4096-byte save buffer
 * from the canonical clean template (safe to call even when CR0.TS == 1). */
void     fpu_init_buffer(void *area);

/* Hostile user-supplied FPU state validators (reject reserved bits -> -DIMON_EINVAL). */
int      fpu_validate_mxcsr(uint32_t mxcsr);
int      fpu_validate_xsave_area(const void *buf, size_t len);

/* Read-only runtime capability queries. */
int      fpu_use_xsave(void);
int      fpu_has_avx(void);
uint32_t fpu_save_size(void);
uint64_t fpu_xcr0(void);
uint32_t fpu_mxcsr_mask(void);

#endif /* DIMON_ARCH_X86_FPU_H */
