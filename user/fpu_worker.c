#include "libdimon.h"
#include <stddef.h>

#ifndef FPU_TAG
#define FPU_TAG 'A'
#endif

struct fpu_work_args {
    uint64_t in_x87[8];
    uint64_t out_x87[8];
    uint8_t  in_vec[512] __attribute__((aligned(32)));
    uint8_t  out_vec[512] __attribute__((aligned(32)));
    uint32_t in_mxcsr;
    uint32_t out_mxcsr;
    uint64_t iters;
};

_Static_assert(offsetof(struct fpu_work_args, in_x87)    == 0,    "in_x87 offset");
_Static_assert(offsetof(struct fpu_work_args, out_x87)   == 64,   "out_x87 offset");
_Static_assert(offsetof(struct fpu_work_args, in_vec)    == 128,  "in_vec offset");
_Static_assert(offsetof(struct fpu_work_args, out_vec)   == 640,  "out_vec offset");
_Static_assert(offsetof(struct fpu_work_args, in_mxcsr)  == 1152, "in_mxcsr offset");
_Static_assert(offsetof(struct fpu_work_args, out_mxcsr) == 1156, "out_mxcsr offset");
_Static_assert(offsetof(struct fpu_work_args, iters)     == 1160, "iters offset");

extern void fpu_exercise_sse(struct fpu_work_args *args);
extern void fpu_exercise_avx(struct fpu_work_args *args);
extern void fpu_poison_and_exit(const struct fpu_work_args *args, int use_avx, int64_t code)
    __attribute__((noreturn));

static struct fpu_work_args g_work __attribute__((aligned(32)));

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
    const int is_a = (FPU_TAG == 'A');
    const int has_avx = detect_avx();

    /* Exercise compiler-generated SSE2 floating-point code in Ring 3. */
    volatile double ca = is_a ? 12.5 : 23.25;
    volatile double cb = is_a ? 4.0  : 8.0;
    volatile double cc = ca * cb + 1.5;
    double expected_cc = is_a ? 51.5 : 187.5;
    if (cc != expected_cc) {
        dimon_puts(is_a ? "[FPU-A] FAIL: compiler SSE2 arithmetic mismatch\n"
                        : "[FPU-B] FAIL: compiler SSE2 arithmetic mismatch\n");
        return 1;
    }

    /* Distinct exact binary64 x87 patterns per process (zero rounding loss across fldl/fstpl). */
    for (int i = 0; i < 8; i++) {
        double v = is_a ? ((double)(100 + i) + (double)(i + 1) * 0.125)
                        : ((double)(200 + i) + (double)(i + 1) * 0.0625);
        g_work.in_x87[i] = double_to_u64(v);
        g_work.out_x87[i] = 0ULL;
    }

    /* Distinct non-zero vector patterns for every byte of XMM0..15 (256B) / YMM0..15 (512B). */
    for (size_t i = 0; i < sizeof(g_work.in_vec); i++) {
        uint8_t val = is_a ? (uint8_t)(((i * 7u + 0x13u) & 0xFFu) | 0x01u)
                           : (uint8_t)(((i * 11u + 0xA4u) & 0xFFu) | 0x02u);
        g_work.in_vec[i] = val;
        g_work.out_vec[i] = 0u;
    }

    /* Distinct non-default MXCSR rounding modes (A=round-down 0x3F80, B=round-up 0x5F80). */
    g_work.in_mxcsr  = is_a ? 0x00003F80u : 0x00005F80u;
    g_work.out_mxcsr = 0u;
    g_work.iters     = 24ULL;

    if (has_avx) {
        fpu_exercise_avx(&g_work);
    } else {
        fpu_exercise_sse(&g_work);
    }

    /* Verify every x87 ST0..ST7 register survived all context switches intact. */
    for (int i = 0; i < 8; i++) {
        if (g_work.out_x87[i] != g_work.in_x87[i]) {
            dimon_puts(is_a ? "[FPU-A] FAIL: x87 register corrupted across context switch\n"
                            : "[FPU-B] FAIL: x87 register corrupted across context switch\n");
            return 2;
        }
    }

    /* Verify every SSE XMM0..XMM15 (256B) or full AVX YMM0..YMM15 (512B) byte survived intact. */
    const size_t vec_bytes = has_avx ? 512u : 256u;
    for (size_t i = 0; i < vec_bytes; i++) {
        if (g_work.out_vec[i] != g_work.in_vec[i]) {
            dimon_puts(is_a ? "[FPU-A] FAIL: SSE/AVX vector register corrupted across context switch\n"
                            : "[FPU-B] FAIL: SSE/AVX vector register corrupted across context switch\n");
            return 3;
        }
    }

    /* Verify MXCSR control bits (rounding mode & masks) survived intact. */
    if ((g_work.out_mxcsr & 0x0000FFC0u) != (g_work.in_mxcsr & 0x0000FFC0u)) {
        dimon_puts(is_a ? "[FPU-A] FAIL: MXCSR corrupted across context switch\n"
                        : "[FPU-B] FAIL: MXCSR corrupted across context switch\n");
        return 4;
    }

    if (is_a) {
        dimon_puts(has_avx ? "[FPU-A] PASS (x87=OK sse=OK avx=ON mxcsr=OK)\n"
                           : "[FPU-A] PASS (x87=OK sse=OK avx=OFF mxcsr=OK)\n");
    } else {
        dimon_puts(has_avx ? "[FPU-B] PASS (x87=OK sse=OK avx=ON mxcsr=OK)\n"
                           : "[FPU-B] PASS (x87=OK sse=OK avx=OFF mxcsr=OK)\n");
    }

    /* Deliberately leave all x87, SSE/AVX registers, and MXCSR dirty on exit
     * so FPUCLEAN.ELF running next proves zero cross-process register leakage. */
    fpu_poison_and_exit(&g_work, has_avx, 0);
}
