#include "user_syscall.h"

__attribute__((section(".text.entry"), noreturn))
void _start(void) {
    uint64_t chunk_size = 65536ULL; /* 16 pages = 64 KiB */
    uint64_t last_va = 0;
    int mapped_chunks = 0;
    int hit_limit = 0;

    /* Repeatedly map 64 KiB anonymous chunks until the per-process memory cap rejects us. */
    for (int i = 0; i < 64; i++) {
        int64_t r = u_mem_map_anon(0, (size_t)chunk_size, DIMON_PROT_READ | DIMON_PROT_WRITE);
        if (r == -DIMON_ENOMEM) {
            hit_limit = 1;
            break;
        }
        if (r < (int64_t)USER_MMAP_BASE) {
            static const char bad[] = "[USER] mem_hog FAIL (unexpected errno)\n";
            u_debug_write(bad, sizeof(bad) - 1);
            u_exit(2);
        }
        volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)r;
        p[0] = (uint64_t)(i + 1);
        p[8191] = ~(uint64_t)(i + 1);
        last_va = (uint64_t)r;
        mapped_chunks++;
        u_yield();
    }

    if (!hit_limit || mapped_chunks <= 0 || last_va == 0) {
        static const char nolim[] = "[USER] mem_hog FAIL (limit not enforced)\n";
        u_debug_write(nolim, sizeof(nolim) - 1);
        u_exit(3);
    }

    /* Unmap one 64 KiB chunk -> quota must decrease so one more 64 KiB map succeeds,
     * and the next one hits -DIMON_ENOMEM again. */
    if (u_mem_unmap(last_va, (size_t)chunk_size) != 0) u_exit(4);
    int64_t r2 = u_mem_map_anon(0, (size_t)chunk_size, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (r2 < (int64_t)USER_MMAP_BASE) u_exit(5);
    int64_t r3 = u_mem_map_anon(0, (size_t)chunk_size, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (r3 != -DIMON_ENOMEM) u_exit(6);

    static const char ok[] = "[USER] mem_hog PASS (limited cleanly, unmap accounted)\n";
    u_debug_write(ok, sizeof(ok) - 1);
    /* Intentionally exit without unmapping the rest so vmm_as_destroy proves 0 frame leaks. */
    u_exit(0);
}
