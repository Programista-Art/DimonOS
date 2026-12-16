#ifndef USER_LIBDIMON_H
#define USER_LIBDIMON_H

#include <stdint.h>
#include <stddef.h>
#include "../arch/x86/syscall.h"

/* Auxiliary vector keys (System V AMD64 ABI, matching arch/x86/elf.h). */
#define AT_NULL   0ULL
#define AT_PHDR   3ULL
#define AT_PHNUM  5ULL
#define AT_PAGESZ 6ULL
#define AT_ENTRY  9ULL

/* Raw x86_64 syscall invocations (ABI v2). */
static inline int64_t dimon_syscall0(uint64_t num) {
    int64_t ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t dimon_syscall1(uint64_t num, uint64_t a1) {
    int64_t ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num), "D"(a1)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t dimon_syscall2(uint64_t num, uint64_t a1, uint64_t a2) {
    int64_t ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num), "D"(a1), "S"(a2)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t dimon_syscall3(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return ret;
}

/* Typed syscall wrappers (implemented in libdimon.c). */
__attribute__((noreturn)) void dimon_exit(int64_t code);
int64_t dimon_debug_write(const char *buf, size_t len);
int64_t dimon_yield(void);
int64_t dimon_get_pid(void);
int64_t dimon_mem_map_anon(uint64_t addr_hint, size_t len, uint64_t prot);
int64_t dimon_mem_unmap(uint64_t addr, size_t len);
int64_t dimon_spawn(const char *path);
int64_t dimon_spawn_limit(const char *path, uint64_t max_pages);
int64_t dimon_set_affinity(uint64_t cpu_mask);
int64_t dimon_get_affinity(uint64_t *out_mask);
int64_t dimon_get_cpu(void);

/* Minimal freestanding user helpers (no libc). */
size_t  dimon_strlen(const char *s);
int     dimon_strcmp(const char *a, const char *b);
int64_t dimon_puts(const char *s);
int     dimon_auxv_get(const uint64_t *auxv, uint64_t type, uint64_t *out_val);

#endif /* USER_LIBDIMON_H */
