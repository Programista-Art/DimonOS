#ifndef USER_SYSCALL_H
#define USER_SYSCALL_H

#include <stdint.h>
#include <stddef.h>
#include "../arch/x86/syscall.h"

static inline int64_t u_syscall3(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t ret;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(num), "D"(a1), "S"(a2), "d"(a3)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static inline int64_t u_syscall2(uint64_t num, uint64_t a1, uint64_t a2) {
    return u_syscall3(num, a1, a2, 0);
}

static inline int64_t u_syscall1(uint64_t num, uint64_t a1) {
    return u_syscall3(num, a1, 0, 0);
}

static inline int64_t u_syscall0(uint64_t num) {
    return u_syscall3(num, 0, 0, 0);
}

__attribute__((noreturn))
static inline void u_exit(int64_t code) {
    u_syscall1(DIMON_SYS_EXIT, (uint64_t)code);
    for (;;) { }
}

static inline int64_t u_debug_write(const char *buf, size_t len) {
    return u_syscall2(DIMON_SYS_DEBUG_WRITE, (uint64_t)(uintptr_t)buf, (uint64_t)len);
}

static inline int64_t u_yield(void) {
    return u_syscall0(DIMON_SYS_YIELD);
}

static inline int64_t u_get_pid(void) {
    return u_syscall0(DIMON_SYS_GET_PID);
}

static inline int64_t u_mem_map_anon(uint64_t hint, size_t len, uint64_t prot) {
    return u_syscall3(DIMON_SYS_MEM_MAP_ANON, hint, (uint64_t)len, prot);
}

static inline int64_t u_mem_unmap(uint64_t addr, size_t len) {
    return u_syscall2(DIMON_SYS_MEM_UNMAP, addr, (uint64_t)len);
}

static inline size_t u_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static inline void u_puts(const char *s) {
    u_debug_write(s, u_strlen(s));
}

#endif /* USER_SYSCALL_H */
