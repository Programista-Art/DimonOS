#include "libdimon.h"

static void fail_at(int code) {
    dimon_puts("[USER] smp_aff FAIL\n");
    dimon_exit(code);
}

int main(void) {
    /* S0.5: Hostile out_mask pointers must fail cleanly with -DIMON_EFAULT. */
    if (dimon_get_affinity((uint64_t *)0) != -DIMON_EFAULT) fail_at(20);
    if (dimon_get_affinity((uint64_t *)0xFFFFFFFF80200000ULL) != -DIMON_EFAULT) fail_at(21);
    if (dimon_get_affinity((uint64_t *)0x0000800000000000ULL) != -DIMON_EFAULT) fail_at(22);
    if (dimon_get_affinity((uint64_t *)0x0000000090000000ULL) != -DIMON_EFAULT) fail_at(23);
    if (dimon_get_affinity((uint64_t *)0x00007FFFFFFFFFFCULL) != -DIMON_EFAULT) fail_at(24);

    /* Read-only user page must fault in copy_to_user() fixup and return -DIMON_EFAULT. */
    int64_t ro_va = dimon_mem_map_anon(0, 4096, DIMON_PROT_READ);
    if (ro_va < (int64_t)USER_MMAP_BASE) fail_at(25);
    if (dimon_get_affinity((uint64_t *)(uintptr_t)ro_va) != -DIMON_EFAULT) fail_at(26);
    if (*(const volatile uint64_t *)(uintptr_t)ro_va != 0ULL) fail_at(27);
    if (dimon_mem_unmap((uint64_t)ro_va, 4096) != 0) fail_at(28);

    uint64_t mask0 = 0ULL;
    if (dimon_get_affinity(&mask0) != 0 || (mask0 & 0xFULL) != 0xFULL) {
        fail_at(1);
    }

    /* S0.5 bit-63 verification path (invoked by test=smp_s0 with bit 63 injected):
     * verify return value is 0 (non-negative) while the returned uint64_t carries bit 63. */
    if ((mask0 & (1ULL << 63)) != 0ULL) {
        if ((int64_t)mask0 >= 0) fail_at(29);
        dimon_puts("[USER] smp_aff PASS (bit63=OK efault=OK)\n");
        return 0;
    }

    /* Hostile affinity calls: zero mask, out-of-range bit, widening attempt. */
    if (dimon_set_affinity(0ULL) != -DIMON_EINVAL) fail_at(2);
    if (dimon_set_affinity(1ULL << 60) != -DIMON_EPERM) fail_at(3);
    if (dimon_set_affinity(mask0 | (1ULL << 50)) != -DIMON_EPERM) fail_at(4);

    /* Narrow to CPUs {1, 2} (mask 0x6) and verify execution stays strictly inside {1, 2}. */
    uint64_t cur_mask = 0ULL;
    if (dimon_set_affinity(0x6ULL) != 0) fail_at(5);
    if (dimon_get_affinity(&cur_mask) != 0 || cur_mask != 0x6ULL) fail_at(6);
    for (int i = 0; i < 20; i++) {
        dimon_yield();
        int64_t c = dimon_get_cpu();
        if (c != 1 && c != 2) fail_at(7);
    }

    /* Widening back to 0x7 or 0xF must be rejected with -DIMON_EPERM. */
    if (dimon_set_affinity(0x7ULL) != -DIMON_EPERM) fail_at(8);
    if (dimon_set_affinity(0xFULL) != -DIMON_EPERM) fail_at(9);
    if (dimon_get_affinity(&cur_mask) != 0 || cur_mask != 0x6ULL) fail_at(10);

    /* Narrow further to single CPU {2} (mask 0x4) and verify exact CPU pinning. */
    if (dimon_set_affinity(0x4ULL) != 0) fail_at(11);
    if (dimon_get_affinity(&cur_mask) != 0 || cur_mask != 0x4ULL) fail_at(12);
    for (int i = 0; i < 12; i++) {
        dimon_yield();
        if (dimon_get_cpu() != 2) fail_at(13);
    }

    /* Switching to an excluded CPU {1} must fail with -DIMON_EPERM. */
    if (dimon_set_affinity(0x2ULL) != -DIMON_EPERM) fail_at(14);
    if (dimon_get_cpu() != 2) fail_at(15);

    dimon_puts("[USER] smp_aff PASS (narrow=OK cpu_check=OK widen_eperm=OK efault=OK)\n");
    return 0;
}
