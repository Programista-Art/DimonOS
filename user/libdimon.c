#include "libdimon.h"

__attribute__((noreturn))
void dimon_exit(int64_t code) {
    dimon_syscall1(DIMON_SYS_EXIT, (uint64_t)code);
    for (;;) {
        __asm__ volatile("ud2");
    }
}

int64_t dimon_debug_write(const char *buf, size_t len) {
    return dimon_syscall2(DIMON_SYS_DEBUG_WRITE, (uint64_t)(uintptr_t)buf, (uint64_t)len);
}

int64_t dimon_yield(void) {
    return dimon_syscall0(DIMON_SYS_YIELD);
}

int64_t dimon_get_pid(void) {
    return dimon_syscall0(DIMON_SYS_GET_PID);
}

int64_t dimon_mem_map_anon(uint64_t addr_hint, size_t len, uint64_t prot) {
    return dimon_syscall3(DIMON_SYS_MEM_MAP_ANON, addr_hint, (uint64_t)len, prot);
}

int64_t dimon_mem_unmap(uint64_t addr, size_t len) {
    return dimon_syscall2(DIMON_SYS_MEM_UNMAP, addr, (uint64_t)len);
}

int64_t dimon_spawn(const char *path) {
    return dimon_syscall2(DIMON_SYS_SPAWN, (uint64_t)(uintptr_t)path, 0ULL);
}

int64_t dimon_spawn_limit(const char *path, uint64_t max_pages) {
    return dimon_syscall2(DIMON_SYS_SPAWN, (uint64_t)(uintptr_t)path, max_pages);
}

int64_t dimon_set_affinity(uint64_t cpu_mask) {
    return dimon_syscall1(DIMON_SYS_SET_AFFINITY, cpu_mask);
}

int64_t dimon_get_affinity(uint64_t *out_mask) {
    return dimon_syscall1(DIMON_SYS_GET_AFFINITY, (uint64_t)(uintptr_t)out_mask);
}

int64_t dimon_get_cpu(void) {
    return dimon_syscall0(DIMON_SYS_GET_CPU);
}

size_t dimon_strlen(const char *s) {
    size_t n = 0;
    while (s[n] != '\0') n++;
    return n;
}

int dimon_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int64_t dimon_puts(const char *s) {
    return dimon_debug_write(s, dimon_strlen(s));
}

int dimon_auxv_get(const uint64_t *auxv, uint64_t type, uint64_t *out_val) {
    if (!auxv || !out_val) return 0;
    for (size_t i = 0; auxv[i] != AT_NULL; i += 2) {
        if (auxv[i] == type) {
            *out_val = auxv[i + 1];
            return 1;
        }
    }
    return 0;
}
