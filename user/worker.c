#include "user_syscall.h"

#ifndef WORKER_TAG
#define WORKER_TAG 'A'
#endif

/* Placed in .data (mapped RW- in page 1) to verify W^X user data access. */
static volatile uint64_t g_worker_counter = 0x1000ULL;

__attribute__((section(".text.entry"), noreturn))
void _start(void) {
    int64_t pid = u_get_pid();
    if (pid <= 0) u_exit(10);

    /* Allocate 2 zero-filled anonymous pages via SYS_MEM_MAP_ANON. */
    int64_t mapped = u_mem_map_anon(0, 8192, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (mapped < (int64_t)USER_MMAP_BASE) u_exit(11);

    volatile uint64_t *buf = (volatile uint64_t *)(uintptr_t)mapped;
    /* Verify zero-fill (no stale physical memory leaked from kernel or prior process). */
    for (size_t i = 0; i < 1024; i++) {
        if (buf[i] != 0ULL) u_exit(12);
    }

    uint64_t magic = (WORKER_TAG == 'A') ? 0xAAAA111122223333ULL : 0xBBBB444455556666ULL;
    buf[0]    = magic;
    buf[512]  = ~magic;
    buf[1023] = magic ^ (uint64_t)pid;

    char line[32];
    line[0] = '[';
    line[1] = 'U';
    line[2] = '-';
    line[3] = WORKER_TAG;
    line[4] = ']';
    line[5] = ' ';
    line[6] = 'p';
    line[7] = 'i';
    line[8] = 'd';
    line[9] = '=';
    line[10] = (char)('0' + (pid % 10));
    line[11] = ' ';
    line[12] = 's';
    line[13] = 't';
    line[14] = 'e';
    line[15] = 'p';
    line[16] = '=';
    line[17] = '0';
    line[18] = '\n';
    line[19] = '\0';

    for (int step = 0; step < 4; step++) {
        g_worker_counter += 1ULL;
        line[17] = (char)('0' + step);
        if (u_debug_write(line, 19) != 19) u_exit(13);
        if (u_yield() != 0) u_exit(14);
        /* Verify anonymous memory survived context switches / CR3 switches intact. */
        if (buf[0] != magic || buf[512] != ~magic || buf[1023] != (magic ^ (uint64_t)pid)) {
            u_exit(15);
        }
    }

    if (g_worker_counter != 0x1004ULL) u_exit(16);
    if (u_mem_unmap((uint64_t)mapped, 8192) != 0) u_exit(17);

    char done[16];
    done[0] = '['; done[1] = 'U'; done[2] = '-'; done[3] = WORKER_TAG;
    done[4] = ']'; done[5] = ' '; done[6] = 'D'; done[7] = 'O';
    done[8] = 'N'; done[9] = 'E'; done[10] = '\n'; done[11] = '\0';
    u_debug_write(done, 11);
    u_exit(0);
}
