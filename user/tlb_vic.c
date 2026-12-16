#include "libdimon.h"

#ifndef TLB_VIC_MODE
#define TLB_VIC_MODE 1
#endif

#define TLB_TEST_VA      0x0000000080000000ULL
#define TLB_READY_MAGIC  0x1122334455667788ULL
#define TLB_REUSE_POISON 0xDEADBEEFCAFEBABEULL

int main(void) {
    volatile uint64_t *slot = (volatile uint64_t *)(uintptr_t)TLB_TEST_VA;

#if TLB_VIC_MODE == 1
    /* Mode 1 (TLBRD.ELF): signal ready, then tight-read TLB_TEST_VA on CPU 1 until
     * CPU 0 unmaps it + shoots down CPU 1's TLB -> must #PF immediately and never
     * observe TLB_REUSE_POISON written to the freed frame. */
    *slot = TLB_READY_MAGIC;
    for (;;) {
        uint64_t v = *slot;
        if (v == TLB_REUSE_POISON) {
            dimon_puts("[TLB-RD] FAIL: read stale reused frame after unmap!\n");
            dimon_exit(1);
        }
    }
#else
    /* Mode 2 (TLBWR.ELF): tight-write TLB_TEST_VA on CPU 1 until CPU 0 downgrades
     * the PTE from RW to RO + shoots down CPU 1's TLB -> must #PF (Err=0x7). */
    uint64_t seq = 1ULL;
    for (;;) {
        *slot = seq++;
    }
#endif
}
