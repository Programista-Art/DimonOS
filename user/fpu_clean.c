#include "libdimon.h"
#include <stddef.h>

struct fpu_clean_snap {
    uint8_t  fx[512]   __attribute__((aligned(64)));
    uint8_t  ymm[512]  __attribute__((aligned(32)));
    uint8_t  fnenv[28];
    uint32_t has_avx;
};

_Static_assert(offsetof(struct fpu_clean_snap, fx)      == 0,    "fx offset");
_Static_assert(offsetof(struct fpu_clean_snap, ymm)     == 512,  "ymm offset");
_Static_assert(offsetof(struct fpu_clean_snap, fnenv)   == 1024, "fnenv offset");
_Static_assert(offsetof(struct fpu_clean_snap, has_avx) == 1052, "has_avx offset");

extern void fpu_capture_initial_state(struct fpu_clean_snap *snap);

static struct fpu_clean_snap g_snap __attribute__((aligned(64)));

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* Compiled with normal USER_CFLAGS (SSE/SSE2 enabled) to verify user FP codegen works. */
static __attribute__((noinline)) int verify_user_sse2_codegen(void) {
    volatile double a = 3.5;
    volatile double b = 2.25;
    volatile double c = a * b + 1.125;
    return (c == 9.0) ? 1 : 0;
}

/* Marked general-regs-only so GCC emits zero x87/SSE instructions before
 * fpu_capture_initial_state() snapshots the raw hardware state inherited at _start. */
__attribute__((target("general-regs-only")))
int main(void) {
    fpu_capture_initial_state(&g_snap);

    /* 1. Verify canonical x87 control/status/tag words (FNINIT defaults). */
    uint16_t fcw      = read_u16(&g_snap.fx[0]);
    uint16_t fsw      = read_u16(&g_snap.fx[2]);
    uint8_t  ftw_abr  = g_snap.fx[4];
    uint16_t ftw_full = read_u16(&g_snap.fnenv[8]);
    uint32_t mxcsr    = read_u32(&g_snap.fx[24]);

    if (fcw != 0x037Fu) {
        dimon_puts("[FPU-CLEAN] FAIL: non-default initial FCW\n");
        return 1;
    }
    if (fsw != 0u) {
        dimon_puts("[FPU-CLEAN] FAIL: non-zero initial FSW\n");
        return 2;
    }
    if (ftw_abr != 0u || ftw_full != 0xFFFFu) {
        dimon_puts("[FPU-CLEAN] FAIL: non-empty initial x87 tag word (register leak)\n");
        return 3;
    }
    if (mxcsr != 0x00001F80u) {
        dimon_puts("[FPU-CLEAN] FAIL: non-default initial MXCSR (state leak)\n");
        return 4;
    }

    /* 2. Verify all 8 x87/MMX register slots (10-byte ST0..ST7 values at fx[32..159]) are 0. */
    for (int st = 0; st < 8; st++) {
        const uint8_t *slot = &g_snap.fx[32 + st * 16];
        for (int b = 0; b < 10; b++) {
            if (slot[b] != 0u) {
                dimon_puts("[FPU-CLEAN] FAIL: non-zero initial ST/MM register (x87 leak)\n");
                return 5;
            }
        }
    }

    /* 3. Verify all 16 SSE XMM0..XMM15 registers (256 bytes at fx[160..415]) are 0. */
    for (int i = 0; i < 256; i++) {
        if (g_snap.fx[160 + i] != 0u) {
            dimon_puts("[FPU-CLEAN] FAIL: non-zero initial XMM register (SSE leak)\n");
            return 6;
        }
    }

    /* 4. When AVX is active, verify all 16 full 256-bit YMM0..YMM15 registers (512 bytes) are 0. */
    if (g_snap.has_avx) {
        for (int i = 0; i < 512; i++) {
            if (g_snap.ymm[i] != 0u) {
                dimon_puts("[FPU-CLEAN] FAIL: non-zero initial YMM register (AVX leak)\n");
                return 7;
            }
        }
    }

    /* 5. Verify compiler-emitted SSE2 floating-point works cleanly after capture. */
    if (!verify_user_sse2_codegen()) {
        dimon_puts("[FPU-CLEAN] FAIL: user SSE2 arithmetic check failed\n");
        return 8;
    }

    if (g_snap.has_avx) {
        dimon_puts("[FPU-CLEAN] PASS (fcw=0x37F ftw=0xFFFF mxcsr=0x1F80 st=0 xmm=0 ymm=0 sse2=OK)\n");
    } else {
        dimon_puts("[FPU-CLEAN] PASS (fcw=0x37F ftw=0xFFFF mxcsr=0x1F80 st=0 xmm=0 ymm=N/A sse2=OK)\n");
    }
    return 0;
}
