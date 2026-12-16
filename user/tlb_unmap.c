#include "libdimon.h"

/* Shared kernel-mapped control page for synchronizing cross-CPU munmap + frame reuse.
 * Word 0 (user -> kernel): phase (1 = touched on CPU 1, 2 = unmapped on CPU 2, 3 = back on CPU 1).
 * Word 1 (user -> kernel): mapped anonymous VA.
 * Word 2 (kernel -> user): ack phase from kernel. */
#define CTRL_VA 0x0000000080000000ULL

int main(void) {
    volatile uint64_t *ctrl = (volatile uint64_t *)(uintptr_t)CTRL_VA;

    /* Wait until kernel has pinned us to CPU 1. */
    while (dimon_get_cpu() != 1) {
        dimon_yield();
    }

    int64_t va = dimon_mem_map_anon(0, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (va <= 0) {
        dimon_puts("[TLB-UNMAP] FAIL: mem_map_anon failed\n");
        return 1;
    }
    volatile uint64_t *page = (volatile uint64_t *)(uintptr_t)va;
    *page = 0xCAFEBABE12345678ULL;
    if (*page != 0xCAFEBABE12345678ULL) {
        dimon_puts("[TLB-UNMAP] FAIL: initial write mismatch\n");
        return 2;
    }

    /* Signal kernel: VA is hot in CPU 1's TLB; ask kernel to migrate us to CPU 2. */
    ctrl[1] = (uint64_t)va;
    __atomic_store_n(&ctrl[0], 1ULL, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ctrl[2], __ATOMIC_ACQUIRE) < 1ULL || dimon_get_cpu() != 2) {
        dimon_yield();
    }

    /* Touch on CPU 2 as well, then munmap from CPU 2 (must shoot down CPU 1's TLB
     * and free frame to PMM before returning). */
    if (*page != 0xCAFEBABE12345678ULL) {
        dimon_puts("[TLB-UNMAP] FAIL: value mismatch on CPU 2\n");
        return 3;
    }
    if (dimon_mem_unmap((uint64_t)va, 4096) != 0) {
        dimon_puts("[TLB-UNMAP] FAIL: mem_unmap failed\n");
        return 4;
    }

    /* Signal kernel: munmap done on CPU 2; kernel immediately allocates/reuses the
     * freed frame and migrates us back to CPU 1. */
    __atomic_store_n(&ctrl[0], 2ULL, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ctrl[2], __ATOMIC_ACQUIRE) < 2ULL || dimon_get_cpu() != 1) {
        dimon_yield();
    }

    /* Dereferencing the unmapped VA back on CPU 1 MUST #PF immediately (proving
     * CPU 1's stale TLB entry was shot down before frame reuse). */
    volatile uint64_t stale = *page;
    (void)stale;
    dimon_puts("[TLB-UNMAP] FAIL: stale TLB read on CPU 1 did NOT fault!\n");
    return 5;
}
