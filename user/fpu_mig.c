#include "libdimon.h"
#include <stddef.h>

struct fpu_work_args {
    uint64_t in_x87[8];
    uint64_t out_x87[8];
    uint8_t  in_vec[512] __attribute__((aligned(32)));
    uint8_t  out_vec[512] __attribute__((aligned(32)));
    uint32_t in_mxcsr;
    uint32_t out_mxcsr;
    uint64_t iters;
};

extern void fpu_exercise_sse(struct fpu_work_args *args);
extern void fpu_exercise_avx(struct fpu_work_args *args);

static struct fpu_work_args g_mig_work __attribute__((aligned(32)));

static int detect_avx(void) {
    uint32_t max_leaf = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(b), "=c"(c), "=d"(d) : "a"(0u));
    if (max_leaf < 1u) return 0;

    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    if ((c1 & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) {
        return 0;
    }

    uint32_t xlo = 0, xhi = 0;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0u));
    return ((xlo & 0x6u) == 0x6u) ? 1 : 0;
}

static uint64_t double_to_u64(double v) {
    union {
        double   d;
        uint64_t u;
    } conv;
    conv.d = v;
    return conv.u;
}

int main(void) {
    const int has_avx = detect_avx();

    /* Distinct binary64 x87 values, 512-byte vector pattern, and round-toward-zero MXCSR (0x7F80). */
    for (int i = 0; i < 8; i++) {
        double v = (double)(300 + i) + (double)(i + 1) * 0.25;
        g_mig_work.in_x87[i] = double_to_u64(v);
        g_mig_work.out_x87[i] = 0ULL;
    }
    for (size_t i = 0; i < sizeof(g_mig_work.in_vec); i++) {
        g_mig_work.in_vec[i] = (uint8_t)(((i * 13u + 0x5Au) & 0xFFu) | 0x04u);
        g_mig_work.out_vec[i] = 0u;
    }
    g_mig_work.in_mxcsr  = 0x00007F80u;
    g_mig_work.out_mxcsr = 0u;
    g_mig_work.iters     = 64ULL;

    dimon_puts("[FPU-MIG] ready\n");

    if (has_avx) {
        fpu_exercise_avx(&g_mig_work);
    } else {
        fpu_exercise_sse(&g_mig_work);
    }

    for (int i = 0; i < 8; i++) {
        if (g_mig_work.out_x87[i] != g_mig_work.in_x87[i]) {
            dimon_puts("[FPU-MIG] FAIL: x87 register corrupted during SMP migration\n");
            return 2;
        }
    }
    const size_t vec_bytes = has_avx ? 512u : 256u;
    for (size_t i = 0; i < vec_bytes; i++) {
        if (g_mig_work.out_vec[i] != g_mig_work.in_vec[i]) {
            dimon_puts("[FPU-MIG] FAIL: SSE/AVX vector register corrupted during SMP migration\n");
            return 3;
        }
    }
    if ((g_mig_work.out_mxcsr & 0x0000FFC0u) != (g_mig_work.in_mxcsr & 0x0000FFC0u)) {
        dimon_puts("[FPU-MIG] FAIL: MXCSR corrupted during SMP migration\n");
        return 4;
    }

    dimon_puts(has_avx ? "[FPU-MIG] PASS (x87=OK sse=OK avx=ON mxcsr=OK)\n"
                       : "[FPU-MIG] PASS (x87=OK sse=OK avx=OFF mxcsr=OK)\n");
    return 0;
}
