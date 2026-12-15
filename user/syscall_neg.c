#include "libdimon.h"

__attribute__((noreturn))
static void fail_at(int code) {
    dimon_puts("[USER] syscall_neg FAIL\n");
    dimon_exit(code);
}

int main(void) {
    int passed = 0;
    char sample[8];
    sample[0] = 'o'; sample[1] = 'k'; sample[2] = '\0';

    /* 1-2: Unknown syscall numbers must return -DIMON_ENOSYS. */
    if (dimon_syscall0(99ULL) != -DIMON_ENOSYS) fail_at(1);
    passed++;
    if (dimon_syscall0(0xFFFFFFFFFFFFFFFFULL) != -DIMON_ENOSYS) fail_at(2);
    passed++;

    /* 3-10: Hostile debug_write pointers and lengths. */
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0ULL, 4ULL) != -DIMON_EFAULT) fail_at(3);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0xFFFFFFFF80200000ULL, 4ULL) != -DIMON_EFAULT) fail_at(4);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0x0000800000000000ULL, 4ULL) != -DIMON_EFAULT) fail_at(5);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0x0000000090000000ULL, 4ULL) != -DIMON_EFAULT) fail_at(6);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0x00007FFFFFFFFFF0ULL, 32ULL) != -DIMON_EFAULT) fail_at(7);
    passed++;
    if (dimon_debug_write(sample, DIMON_DEBUG_WRITE_MAX + 1ULL) != -DIMON_EINVAL) fail_at(8);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, (uint64_t)(uintptr_t)sample, 0xFFFFFFFFFFFFFFFFULL) != -DIMON_EINVAL) fail_at(9);
    passed++;
    if (dimon_syscall2(DIMON_SYS_DEBUG_WRITE, 0ULL, 0ULL) != 0) fail_at(10);
    passed++;

    /* 11-20: Hostile mem_map_anon arguments. */
    if (dimon_mem_map_anon(0, 0, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(11);
    passed++;
    if (dimon_mem_map_anon(0, 123, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(12);
    passed++;
    if (dimon_mem_map_anon(0, 1ULL << 30, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(13);
    passed++;
    if (dimon_mem_map_anon(0, 4096, 0) != -DIMON_EINVAL) fail_at(14);
    passed++;
    if (dimon_mem_map_anon(0, 4096, DIMON_PROT_READ | (1ULL << 10)) != -DIMON_EINVAL) fail_at(15);
    passed++;
    if (dimon_mem_map_anon(0, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE | DIMON_PROT_EXEC) != -DIMON_EACCES) fail_at(16);
    passed++;
    if (dimon_mem_map_anon(USER_MMAP_BASE + 1ULL, 4096, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(17);
    passed++;
    if (dimon_mem_map_anon(0xFFFFFFFF80200000ULL, 4096, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(18);
    passed++;
    if (dimon_mem_map_anon(USER_MMAP_END - 4096ULL, 8192, DIMON_PROT_READ) != -DIMON_EINVAL) fail_at(19);
    passed++;

    int64_t fixed = dimon_mem_map_anon(USER_MMAP_BASE, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE);
    if (fixed != (int64_t)USER_MMAP_BASE) fail_at(20);
    if (dimon_mem_map_anon(USER_MMAP_BASE, 4096, DIMON_PROT_READ | DIMON_PROT_WRITE) != -DIMON_EEXIST) fail_at(21);
    passed++;

    /* 21-30: Hostile mem_unmap arguments and atomic range check. */
    if (dimon_mem_unmap(USER_MMAP_BASE, 0) != -DIMON_EINVAL) fail_at(22);
    passed++;
    if (dimon_mem_unmap(USER_MMAP_BASE + 1ULL, 4096) != -DIMON_EINVAL) fail_at(23);
    passed++;
    if (dimon_mem_unmap(USER_MMAP_BASE, 123) != -DIMON_EINVAL) fail_at(24);
    passed++;
    if (dimon_mem_unmap(0xFFFFFFFF80200000ULL, 4096) != -DIMON_EINVAL) fail_at(25);
    passed++;
    if (dimon_mem_unmap((uint64_t)(uintptr_t)&main & ~0xFFFULL, 4096) != -DIMON_EINVAL) fail_at(26);
    passed++;
    if (dimon_mem_unmap((uint64_t)(uintptr_t)&sample & ~0xFFFULL, 4096) != -DIMON_EINVAL) fail_at(27);
    passed++;
    if (dimon_mem_unmap(USER_MMAP_BASE + 0x10000ULL, 4096) != -DIMON_EINVAL) fail_at(28);
    passed++;
    /* Partially mapped range: page 0 is mapped, page 1 is unmapped -> must fail atomically. */
    if (dimon_mem_unmap(USER_MMAP_BASE, 8192) != -DIMON_EINVAL) fail_at(29);
    passed++;
    /* Page 0 must still be mapped, and valid unmap succeeds cleanly. */
    if (dimon_mem_unmap(USER_MMAP_BASE, 4096) != 0) fail_at(30);
    passed++;
    /* Double unmap must fail cleanly. */
    if (dimon_mem_unmap(USER_MMAP_BASE, 4096) != -DIMON_EINVAL) fail_at(31);
    passed++;

    if (passed == 30) {
        dimon_puts("[USER] syscall_neg PASS (30/30)\n");
        return 0;
    }
    fail_at(99);
}
