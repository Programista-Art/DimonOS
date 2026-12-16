#include "libdimon.h"

static void fail_at(int code) {
    dimon_puts("[USER] smp_aff FAIL\n");
    dimon_exit(code);
}

int main(void) {
    int64_t mask0 = dimon_get_affinity();
    if (mask0 <= 0 || ((uint64_t)mask0 & 0xFULL) != 0xFULL) {
        fail_at(1);
    }

    /* Hostile affinity calls: zero mask, out-of-range bit, widening attempt. */
    if (dimon_set_affinity(0ULL) != -DIMON_EINVAL) fail_at(2);
    if (dimon_set_affinity(1ULL << 60) != -DIMON_EPERM) fail_at(3);
    if (dimon_set_affinity((uint64_t)mask0 | (1ULL << 50)) != -DIMON_EPERM) fail_at(4);

    /* Narrow to CPUs {1, 2} (mask 0x6) and verify execution stays strictly inside {1, 2}. */
    if (dimon_set_affinity(0x6ULL) != 0) fail_at(5);
    if (dimon_get_affinity() != 0x6) fail_at(6);
    for (int i = 0; i < 20; i++) {
        dimon_yield();
        int64_t c = dimon_get_cpu();
        if (c != 1 && c != 2) fail_at(7);
    }

    /* Widening back to 0x7 or 0xF must be rejected with -DIMON_EPERM. */
    if (dimon_set_affinity(0x7ULL) != -DIMON_EPERM) fail_at(8);
    if (dimon_set_affinity(0xFULL) != -DIMON_EPERM) fail_at(9);
    if (dimon_get_affinity() != 0x6) fail_at(10);

    /* Narrow further to single CPU {2} (mask 0x4) and verify exact CPU pinning. */
    if (dimon_set_affinity(0x4ULL) != 0) fail_at(11);
    if (dimon_get_affinity() != 0x4) fail_at(12);
    for (int i = 0; i < 12; i++) {
        dimon_yield();
        if (dimon_get_cpu() != 2) fail_at(13);
    }

    /* Switching to an excluded CPU {1} must fail with -DIMON_EPERM. */
    if (dimon_set_affinity(0x2ULL) != -DIMON_EPERM) fail_at(14);
    if (dimon_get_cpu() != 2) fail_at(15);

    dimon_puts("[USER] smp_aff PASS (narrow=OK cpu_check=OK widen_eperm=OK)\n");
    return 0;
}
