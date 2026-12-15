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
#else
#error "Unknown CRASH_MODE"
#endif
    /* Must never be reached; exit with error code if fault did not fire. */
    return 99;
}
