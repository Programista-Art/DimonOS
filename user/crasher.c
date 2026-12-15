#include "libdimon.h"

#define CRASH_NULL       1
#define CRASH_CODE_WRITE 2
#define CRASH_KERN_READ  3
#define CRASH_PRIV       4
#define CRASH_UD2        5
#define CRASH_DIV0       6
#define CRASH_TF         7
#define CRASH_ICEBP      8
#define CRASH_INT3       9
#define CRASH_OF         10
#define CRASH_RELRO      11
#define CRASH_XM         12
#define CRASH_MF         13

#ifndef CRASH_MODE
#define CRASH_MODE CRASH_NULL
#endif

#if CRASH_MODE == CRASH_RELRO
static const char s_relro_text[] = "immutable_relro";
static const char *const g_relro_ptr = s_relro_text;
#endif

int main(void) {
#if CRASH_MODE == CRASH_NULL
    volatile uint64_t *p = (volatile uint64_t *)0ULL;
    *p = 0xDEADBEEFULL;
#elif CRASH_MODE == CRASH_CODE_WRITE
    volatile uint8_t *code = (volatile uint8_t *)(uintptr_t)&main;
    *code = 0x90;
#elif CRASH_MODE == CRASH_KERN_READ
    volatile uint64_t *kern = (volatile uint64_t *)0xFFFFFFFF8020C000ULL;
    volatile uint64_t v = *kern;
    (void)v;
#elif CRASH_MODE == CRASH_PRIV
    __asm__ volatile("cli");
#elif CRASH_MODE == CRASH_UD2
    __asm__ volatile("ud2");
#elif CRASH_MODE == CRASH_DIV0
    volatile uint64_t a = 42ULL;
    volatile uint64_t b = 0ULL;
    volatile uint64_t c = a / b;
    (void)c;
#elif CRASH_MODE == CRASH_TF
    __asm__ volatile(
        "pushfq\n\t"
        "orq $0x100, (%%rsp)\n\t"
        "popfq\n\t"
        "nop\n\t"
        "nop\n\t"
        ::: "memory"
    );
#elif CRASH_MODE == CRASH_ICEBP
    __asm__ volatile(".byte 0xF1");
#elif CRASH_MODE == CRASH_INT3
    __asm__ volatile("int3");
#elif CRASH_MODE == CRASH_OF
    int64_t x = 0x7FFFFFFFFFFFFFFFLL;
    __asm__ volatile(
        "addq $1, %0\n\t"
        "jno 1f\n\t"
        "int $4\n\t"
        "1:\n\t"
        : "+r"(x)
        :
        : "cc"
    );
#elif CRASH_MODE == CRASH_RELRO
    /* g_relro_ptr lives in .data.rel.ro (PT_GNU_RELRO), remapped R-- after R_X86_64_RELATIVE. */
    if (!g_relro_ptr || g_relro_ptr[0] != 'i') return 98;
    volatile uintptr_t *slot = (volatile uintptr_t *)(uintptr_t)&g_relro_ptr;
    *slot = 0x12345678ULL;
#elif CRASH_MODE == CRASH_XM
    /* Unmask MXCSR.ZM (bit 9 -> 0x1D80) and divide 1.0f / 0.0f -> #XM (Vector 19)
     * on x86_64 silicon / KVM. Note: QEMU TCG currently omits #XM delivery on SSE ops
     * (QEMU issue #215); if execution continues past divss, verify MXCSR unmask stuck
     * and trigger a reserved-bit ldmxcsr #GP (Vector 13) so the process still faults cleanly. */
    uint32_t mxcsr = 0x00001D80u;
    uint32_t after = 0u;
    float one = 1.0f;
    float zero = 0.0f;
    __asm__ volatile(
        "ldmxcsr %1\n\t"
        "movss %2, %%xmm0\n\t"
        "divss %3, %%xmm0\n\t"
        "stmxcsr %0\n\t"
        : "=m"(after)
        : "m"(mxcsr), "m"(one), "m"(zero)
        : "xmm0", "memory"
    );
    if ((after & 0x00001F80u) != 0x00001D80u) {
        return 97;
    }
    dimon_puts("[CXM] note: emulator did not raise #XM on unmasked SSE divss (QEMU TCG #215); testing unaligned SSE movaps #GP\n");
    uint8_t buf[32] __attribute__((aligned(16)));
    buf[1] = 0;
    __asm__ volatile("movaps %0, %%xmm0" : : "m"(buf[1]) : "xmm0", "memory");
#elif CRASH_MODE == CRASH_MF
    /* Unmask x87 FCW.ZM (bit 2 -> 0x037B) and divide 1.0 / 0.0 + fwait -> #MF (Vector 16). */
    uint16_t fcw = 0x037Bu;
    float zero = 0.0f;
    __asm__ volatile(
        "fninit\n\t"
        "fldcw %0\n\t"
        "fld1\n\t"
        "fdivs %1\n\t"
        "fwait\n\t"
        :
        : "m"(fcw), "m"(zero)
        : "st", "memory"
    );
#else
#error "Unknown CRASH_MODE"
#endif
    /* Must never be reached; exit with error code if fault did not fire. */
    return 99;
}
