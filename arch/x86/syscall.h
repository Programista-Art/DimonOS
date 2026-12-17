#ifndef ARCH_X86_SYSCALL_H
#define ARCH_X86_SYSCALL_H

#include <stdint.h>

#define DIMON_SYSCALL_ABI_VERSION 4u

/* Fixed v1 + v2 + v3 + v4 syscall numbers (see docs/SYSCALL_ABI.md). */
#define DIMON_SYS_EXIT          0ULL
#define DIMON_SYS_DEBUG_WRITE   1ULL
#define DIMON_SYS_YIELD         2ULL
#define DIMON_SYS_GET_PID       3ULL
#define DIMON_SYS_MEM_MAP_ANON  4ULL
#define DIMON_SYS_MEM_UNMAP     5ULL
#define DIMON_SYS_SPAWN         6ULL
#define DIMON_SYS_SET_AFFINITY  7ULL /* Narrow own CPU affinity mask (validated; cannot widen) */
#define DIMON_SYS_GET_AFFINITY  8ULL /* Write current 64-bit CPU affinity mask to user uint64_t *out_mask */
#define DIMON_SYS_GET_CPU       9ULL /* Query executing logical CPU index */
#define DIMON_SYS_COUNT         10ULL

/* Protection flags for SYS_MEM_MAP_ANON (strict W^X enforced). */
#define DIMON_PROT_READ   (1ULL << 0)
#define DIMON_PROT_WRITE  (1ULL << 1)
#define DIMON_PROT_EXEC   (1ULL << 2)
#define DIMON_PROT_ALL    (DIMON_PROT_READ | DIMON_PROT_WRITE | DIMON_PROT_EXEC)

/* Syscall limits & user virtual layout constants. */
#define DIMON_DEBUG_WRITE_MAX     256ULL
#define DIMON_SPAWN_PATH_MAX      128ULL
#define DIMON_MMAP_MAX_BYTES      (4ULL * 1024ULL * 1024ULL)

#define DIMON_PROC_DEFAULT_PAGES  16384ULL /* 64 MiB default per-process page limit */
#define DIMON_PROC_HARD_MAX_PAGES 65536ULL /* 256 MiB hard ceiling per process */
#define DIMON_PROC_MAX_CHILDREN   4u       /* max concurrent live child processes per parent */
#define DIMON_MAX_USER_PROCS      12u      /* global concurrent user process cap */

#ifndef DIMON_PROC_MAX_PAGES
#define DIMON_PROC_MAX_PAGES      DIMON_PROC_DEFAULT_PAGES
#endif

/* User virtual layout & ASLR entropy parameters (28 bits per region). */
#define USER_PIE_ASLR_BITS    28u
#define USER_PIE_BIAS_MIN     0x0000000100000000ULL /* 4 GiB */
#define USER_PIE_BIAS_MAX     0x0000010200000000ULL /* 4 GiB + 1 TiB + 4 GiB headroom */
#define USER_IMAGE_MAX        0x0000020000000000ULL /* 2 TiB upper bound for ELF images */

#define USER_MMAP_ASLR_BITS   28u
#define USER_MMAP_BASE        0x0000100000000000ULL /* 16 TiB anonymous mmap arena base */
#define USER_MMAP_END         0x0000200000000000ULL /* 32 TiB anonymous mmap arena end */

#define USER_STACK_ASLR_BITS  28u
#define USER_STACK_REGION_TOP 0x00007FFFFFFFF000ULL /* top canonical guard above */
#define USER_STACK_TOP        USER_STACK_REGION_TOP
#define USER_STACK_SIZE       16384ULL
#define USER_STACK_BASE       (USER_STACK_TOP - USER_STACK_SIZE)
#define USER_STACK_GUARD      (USER_STACK_BASE - 4096ULL)

/* Negated errno values returned in rax on error. */
#define DIMON_EPERM        1
#define DIMON_ENOENT       2
#define DIMON_ENOEXEC      8
#define DIMON_EAGAIN       11
#define DIMON_ENOMEM       12
#define DIMON_EACCES       13
#define DIMON_EFAULT       14
#define DIMON_EEXIST       17
#define DIMON_EINVAL       22
#define DIMON_ENAMETOOLONG 36
#define DIMON_ENOSYS       38

#ifdef BAREMETAL
#include <stddef.h>
int process_spawn_elf_buf(const char *name, const char *argv0,
                          const uint8_t *buf, size_t len, uint64_t max_pages);
int process_spawn_elf_fs(const char *path, uint64_t max_pages);
#endif

#endif /* ARCH_X86_SYSCALL_H */
