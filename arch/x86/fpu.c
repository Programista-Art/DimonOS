#include "fpu.h"
#include "io.h"
#include "syscall.h"

void *memset(void *s, int c, size_t n);
void *memcpy(void *dest, const void *src, size_t n);
void  serial_printf(const char *fmt, ...);

/* CR0 bits */
#define CR0_MP (1ULL << 1)
#define CR0_EM (1ULL << 2)
#define CR0_TS (1ULL << 3)
#define CR0_NE (1ULL << 5)

/* CR4 bits */
#define CR4_OSFXSR     (1ULL << 9)
#define CR4_OSXMMEXCPT (1ULL << 10)
#define CR4_OSXSAVE    (1ULL << 18)

static int      g_fpu_use_xsave  = 0;
static int      g_fpu_has_avx    = 0;
static uint32_t g_fpu_save_size  = FPU_FXSAVE_SIZE;
static uint64_t g_fpu_xcr0       = FPU_XCR0_X87 | FPU_XCR0_SSE;
static uint32_t g_fpu_mxcsr_mask = FPU_FALLBACK_MXCSR_MASK;

/* Canonical clean state image (64-byte aligned, full 4096-byte page).
 * Used both to initialize every new user process buffer and to scrub
 * hardware FPU/SSE/AVX registers when leaving Ring 3 for kernel threads. */
static uint8_t g_fpu_clean_template[FPU_MAX_SAVE_SIZE] __attribute__((aligned(64)));

static inline uint64_t read_cr0(void) {
    uint64_t val = 0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(val));
    return val;
}

static inline void write_cr0(uint64_t val) {
    __asm__ volatile("movq %0, %%cr0" : : "r"(val) : "memory");
}

static inline uint64_t read_cr4(void) {
    uint64_t val = 0;
    __asm__ volatile("movq %%cr4, %0" : "=r"(val));
    return val;
}

static inline void write_cr4(uint64_t val) {
    __asm__ volatile("movq %0, %%cr4" : : "r"(val) : "memory");
}

static inline void xsetbv0(uint64_t val) {
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("xsetbv" : : "c"(0u), "a"(lo), "d"(hi) : "memory");
}

static void fpu_panic(const char *msg) {
    serial_printf("[PANIC] FPU init failed: %s\nSystem halted.\n", msg);
    for (;;) {
        cli();
        hlt();
    }
}

void fpu_enable(void) {
    __asm__ volatile("clts" : : : "memory");
}

void fpu_disable_for_kernel(void) {
    uint64_t cr0 = read_cr0();
    if (!(cr0 & CR0_TS)) {
        write_cr0(cr0 | CR0_TS);
    }
}

void fpu_save(void *area) {
    if (!area) return;
    if (g_fpu_use_xsave) {
        uint32_t lo = (uint32_t)(g_fpu_xcr0 & 0xFFFFFFFFULL);
        uint32_t hi = (uint32_t)(g_fpu_xcr0 >> 32);
        __asm__ volatile("xsave64 (%0)"
                         :
                         : "r"(area), "a"(lo), "d"(hi)
                         : "memory");
    } else {
        __asm__ volatile("fxsave64 (%0)"
                         :
                         : "r"(area)
                         : "memory");
    }
}

void fpu_restore(const void *area) {
    if (!area) return;
    if (g_fpu_use_xsave) {
        uint32_t lo = (uint32_t)(g_fpu_xcr0 & 0xFFFFFFFFULL);
        uint32_t hi = (uint32_t)(g_fpu_xcr0 >> 32);
        __asm__ volatile("xrstor64 (%0)"
                         :
                         : "r"(area), "a"(lo), "d"(hi)
                         : "memory");
    } else {
        __asm__ volatile("fxrstor64 (%0)"
                         :
                         : "r"(area)
                         : "memory");
    }
}

void fpu_restore_clean(void) {
    fpu_restore(g_fpu_clean_template);
}

void fpu_init_buffer(void *area) {
    if (!area) return;
    memcpy(area, g_fpu_clean_template, FPU_MAX_SAVE_SIZE);
}

int fpu_validate_mxcsr(uint32_t mxcsr) {
    if ((mxcsr & ~g_fpu_mxcsr_mask) != 0u) {
        return -DIMON_EINVAL;
    }
    return 0;
}

int fpu_validate_xsave_area(const void *buf, size_t len) {
    if (!buf || len < (size_t)g_fpu_save_size) {
        return -DIMON_EINVAL;
    }

    const uint8_t *p = (const uint8_t *)buf;

    /* Offset 24 in legacy FXSAVE/XSAVE layout is 32-bit MXCSR. */
    uint32_t mxcsr = 0;
    memcpy(&mxcsr, p + 24, sizeof(mxcsr));
    if (fpu_validate_mxcsr(mxcsr) != 0) {
        return -DIMON_EINVAL;
    }

    if (g_fpu_use_xsave) {
        if (len < (size_t)FPU_MIN_XSAVE_SIZE) {
            return -DIMON_EINVAL;
        }
        uint64_t xstate_bv = 0;
        uint64_t xcomp_bv  = 0;
        memcpy(&xstate_bv, p + FPU_XSAVE_HDR_OFFSET, sizeof(xstate_bv));
        memcpy(&xcomp_bv,  p + FPU_XSAVE_HDR_OFFSET + 8u, sizeof(xcomp_bv));

        /* XRSTOR #GPs if xstate_bv sets any feature not enabled in XCR0. */
        if ((xstate_bv & ~g_fpu_xcr0) != 0ULL) {
            return -DIMON_EINVAL;
        }
        /* Standard (non-compacted) XSAVE requires xcomp_bv == 0. */
        if (xcomp_bv != 0ULL) {
            return -DIMON_EINVAL;
        }
        /* Bytes [16..63] of the 64-byte XSAVE header are strictly reserved (must be 0). */
        for (size_t i = 16u; i < FPU_XSAVE_HDR_SIZE; i++) {
            if (p[FPU_XSAVE_HDR_OFFSET + i] != 0u) {
                return -DIMON_EINVAL;
            }
        }
    }

    return 0;
}

void fpu_init(void) {
    uint32_t max_leaf = 0, b0 = 0, c0 = 0, d0 = 0;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(b0), "=c"(c0), "=d"(d0) : "a"(0u));
    if (max_leaf < 1u) {
        fpu_panic("CPUID leaf 1 unsupported");
    }

    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));

    const int has_fxsr  = (d1 & (1u << 24)) != 0;
    const int has_sse   = (d1 & (1u << 25)) != 0;
    const int has_sse2  = (d1 & (1u << 26)) != 0;
    const int has_xsave = (c1 & (1u << 26)) != 0;
    const int has_avx   = (c1 & (1u << 28)) != 0;

    if (!has_fxsr || !has_sse || !has_sse2) {
        fpu_panic("CPU lacks mandatory FXSR/SSE/SSE2 baseline");
    }

    /* Enable native x87 exception reporting (#MF) and clear EM/TS during init. */
    uint64_t cr0 = read_cr0();
    cr0 &= ~(CR0_EM | CR0_TS);
    cr0 |= (CR0_MP | CR0_NE);
    write_cr0(cr0);

    /* Enable FXSAVE/FXRSTOR, SSE/SSE2, and native SIMD exception reporting (#XM). */
    uint64_t cr4 = read_cr4();
    cr4 |= (CR4_OSFXSR | CR4_OSXMMEXCPT);
    if (has_xsave && max_leaf >= 0xDu) {
        cr4 |= CR4_OSXSAVE;
    }
    write_cr4(cr4);

    if (has_xsave && max_leaf >= 0xDu) {
        uint32_t ad = 0xDu, bd = 0, cd = 0u, dd = 0;
        __asm__ volatile("cpuid" : "+a"(ad), "=b"(bd), "+c"(cd), "=d"(dd));
        if ((ad & (uint32_t)(FPU_XCR0_X87 | FPU_XCR0_SSE)) != (uint32_t)(FPU_XCR0_X87 | FPU_XCR0_SSE)) {
            fpu_panic("CPUID 0xD.0 does not support x87+SSE in XCR0");
        }

        /* Enable x87 + SSE, plus AVX when supported. AVX-512 (bits 5..7) is
         * deliberately not enabled in Phase 1D (documented in PHASE1D_FPU_DESIGN.md). */
        uint64_t xcr0 = FPU_XCR0_X87 | FPU_XCR0_SSE;
        if (has_avx && (ad & (uint32_t)FPU_XCR0_AVX) != 0u) {
            xcr0 |= FPU_XCR0_AVX;
        }
        xsetbv0(xcr0);

        /* Re-query CPUID 0xD.0 after xsetbv: EBX reports exact save area size for XCR0. */
        ad = 0xDu; bd = 0; cd = 0u; dd = 0;
        __asm__ volatile("cpuid" : "+a"(ad), "=b"(bd), "+c"(cd), "=d"(dd));
        if (bd < FPU_MIN_XSAVE_SIZE || bd > FPU_MAX_SAVE_SIZE) {
            fpu_panic("CPUID 0xD.0 save area size out of [576..4096] range");
        }

        g_fpu_use_xsave = 1;
        g_fpu_xcr0      = xcr0;
        g_fpu_has_avx   = ((xcr0 & FPU_XCR0_AVX) != 0ULL) ? 1 : 0;
        g_fpu_save_size = bd;
    } else {
        g_fpu_use_xsave = 0;
        g_fpu_xcr0      = FPU_XCR0_X87 | FPU_XCR0_SSE;
        g_fpu_has_avx   = 0;
        g_fpu_save_size = FPU_FXSAVE_SIZE;
    }

    /* Probe hardware MXCSR_MASK using fninit + ldmxcsr + fxsave64. */
    memset(g_fpu_clean_template, 0, sizeof(g_fpu_clean_template));
    uint32_t def_mxcsr = FPU_DEFAULT_MXCSR;
    __asm__ volatile("fninit\n\t"
                     "ldmxcsr %0\n\t"
                     "fxsave64 (%1)"
                     :
                     : "m"(def_mxcsr), "r"(g_fpu_clean_template)
                     : "memory");

    uint32_t hw_mask = 0;
    memcpy(&hw_mask, &g_fpu_clean_template[28], sizeof(hw_mask));
    if (hw_mask == 0u) {
        hw_mask = FPU_FALLBACK_MXCSR_MASK;
    }
    g_fpu_mxcsr_mask = hw_mask;

    /* Construct the canonical clean template explicitly (zeroed registers, default control words). */
    memset(g_fpu_clean_template, 0, sizeof(g_fpu_clean_template));
    uint16_t fcw = FPU_DEFAULT_FCW;
    uint16_t fsw = 0u;
    uint8_t  ftw = 0u; /* Abridged FXSAVE/XSAVE tag word 0x00 => all 8 x87 slots empty (FNSTENV FTW=0xFFFF). */
    memcpy(&g_fpu_clean_template[0],  &fcw,              sizeof(fcw));
    memcpy(&g_fpu_clean_template[2],  &fsw,              sizeof(fsw));
    memcpy(&g_fpu_clean_template[4],  &ftw,              sizeof(ftw));
    memcpy(&g_fpu_clean_template[24], &def_mxcsr,        sizeof(def_mxcsr));
    memcpy(&g_fpu_clean_template[28], &g_fpu_mxcsr_mask, sizeof(g_fpu_mxcsr_mask));

    if (g_fpu_use_xsave) {
        /* Set xstate_bv = x87|SSE so XRSTOR explicitly loads FCW/FTW/MXCSR + zeroed x87/XMM
         * and puts upper YMM halves (bit 2 == 0) into hardware init state (all zeros). */
        uint64_t xstate_bv = FPU_XCR0_X87 | FPU_XCR0_SSE;
        uint64_t xcomp_bv  = 0ULL;
        memcpy(&g_fpu_clean_template[FPU_XSAVE_HDR_OFFSET],      &xstate_bv, sizeof(xstate_bv));
        memcpy(&g_fpu_clean_template[FPU_XSAVE_HDR_OFFSET + 8u], &xcomp_bv,  sizeof(xcomp_bv));
    }

    if (fpu_validate_xsave_area(g_fpu_clean_template, g_fpu_save_size) != 0) {
        fpu_panic("canonical clean FPU template failed self-validation");
    }

    /* Establish clean hardware state, then set CR0.TS=1 so kernel threads trap #NM on accidental FPU use. */
    fpu_restore_clean();
    fpu_disable_for_kernel();

    if (g_fpu_use_xsave) {
        serial_printf("[FPU] Mode=XSAVE/XRSTOR XCR0=0x%llX save_size=%uB AVX=%s MXCSR_MASK=0x%08X (CR0.TS=1 kernel guard)\n",
                      (unsigned long long)g_fpu_xcr0,
                      (unsigned)g_fpu_save_size,
                      g_fpu_has_avx ? "ON" : "OFF",
                      (unsigned)g_fpu_mxcsr_mask);
    } else {
        serial_printf("[FPU] Mode=FXSAVE/FXRSTOR (XSAVE absent) save_size=%uB AVX=OFF MXCSR_MASK=0x%08X (CR0.TS=1 kernel guard)\n",
                      (unsigned)g_fpu_save_size,
                      (unsigned)g_fpu_mxcsr_mask);
    }
}

int      fpu_use_xsave(void)  { return g_fpu_use_xsave; }
int      fpu_has_avx(void)    { return g_fpu_has_avx; }
uint32_t fpu_save_size(void)  { return g_fpu_save_size; }
uint64_t fpu_xcr0(void)       { return g_fpu_xcr0; }
uint32_t fpu_mxcsr_mask(void) { return g_fpu_mxcsr_mask; }
