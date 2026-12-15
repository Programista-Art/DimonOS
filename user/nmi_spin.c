#include "libdimon.h"

/* Strictly above USER_PIE_BIAS_MAX (0x50000000) and below USER_MMAP_BASE (0x1000000000). */
#define NMI_FLAG_VA 0x0000000080000000ULL

int main(void) {
    dimon_puts("[TEST] nmi_user_ready\n");

    /* Spin in Ring 3 until the kernel observes the injected HMP NMI and sets *flag = 1. */
    const volatile uint64_t *flag = (const volatile uint64_t *)(uintptr_t)NMI_FLAG_VA;
    volatile uint64_t acc = 0;
    while (*flag == 0ULL) {
        for (uint64_t k = 0; k < 200000ULL; k++) {
            acc += k;
            if (*flag != 0ULL) break;
        }
        dimon_yield();
    }
    (void)acc;

    dimon_puts("[TEST] nmi_user_done\n");
    return 0;
}
