#include "user_syscall.h"

#define CRASH_NULL       1
#define CRASH_CODE_WRITE 2
#define CRASH_KERN_READ  3
#define CRASH_PRIV       4
#define CRASH_UD2        5
#define CRASH_DIV0       6

#ifndef CRASH_MODE
#define CRASH_MODE CRASH_NULL
#endif

__attribute__((section(".text.entry"), noreturn))
void _start(void) {
#if CRASH_MODE == CRASH_NULL
    volatile uint64_t *p = (volatile uint64_t *)0ULL;
    *p = 0xDEADBEEFULL;
#elif CRASH_MODE == CRASH_CODE_WRITE
    volatile uint8_t *code = (volatile uint8_t *)(uintptr_t)_start;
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
#else
#error "Unknown CRASH_MODE"
#endif
    /* Must never be reached; exit with error code if fault did not fire. */
    u_exit(99);
}
