#include "user_syscall.h"

#define NMI_FLAG_VA 0x0000000050000000ULL

__attribute__((section(".text.entry"), noreturn))
void _start(void) {
    static const char ready[] = "[TEST] nmi_user_ready\n";
    u_debug_write(ready, sizeof(ready) - 1);

    /* Spin in Ring 3 until the kernel observes the injected HMP NMI and sets *flag = 1. */
    const volatile uint64_t *flag = (const volatile uint64_t *)(uintptr_t)NMI_FLAG_VA;
    volatile uint64_t acc = 0;
    while (*flag == 0ULL) {
        for (uint64_t k = 0; k < 200000ULL; k++) {
            acc += k;
            if (*flag != 0ULL) break;
        }
        u_yield();
    }
    (void)acc;

    static const char done[] = "[TEST] nmi_user_done\n";
    u_debug_write(done, sizeof(done) - 1);
    u_exit(0);
}
