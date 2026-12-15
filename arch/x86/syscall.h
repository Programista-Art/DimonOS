#ifndef ARCH_X86_SYSCALL_H
#define ARCH_X86_SYSCALL_H

#include <stdint.h>

#define DIMON_SYSCALL_ABI_VERSION 1u

/* Fixed v1 syscall numbers (see docs/SYSCALL_ABI.md). */
#define DIMON_SYS_EXIT          0ULL
#define DIMON_SYS_DEBUG_WRITE   1ULL
#define DIMON_SYS_YIELD         2ULL
#define DIMON_SYS_GET_PID       3ULL
#define DIMON_SYS_MEM_MAP_ANON  4ULL
#define DIMON_SYS_MEM_UNMAP     5ULL
#define DIMON_SYS_COUNT         6ULL

/* Protection flags for SYS_MEM_MAP_ANON (strict W^X enforced). */
#define DIMON_PROT_READ   (1ULL << 0)
#define DIMON_PROT_WRITE  (1ULL << 1)
#define DIMON_PROT_EXEC   (1ULL << 2)
#define DIMON_PROT_ALL    (DIMON_PROT_READ | DIMON_PROT_WRITE | DIMON_PROT_EXEC)

/* Syscall limits & user virtual layout constants. */
#define DIMON_DEBUG_WRITE_MAX 256ULL
#define DIMON_MMAP_MAX_BYTES  (4ULL * 1024ULL * 1024ULL)

#ifndef DIMON_PROC_MAX_PAGES
#define DIMON_PROC_MAX_PAGES  512ULL /* 2 MiB default per-process page limit (image + stack + anon) */
#endif

#define USER_IMAGE_BASE   0x0000000000400000ULL
#define USER_MMAP_BASE    0x0000001000000000ULL
#define USER_MMAP_END     0x0000002000000000ULL
#define USER_STACK_TOP    0x00007FFFFFFFF000ULL
#define USER_STACK_SIZE   16384ULL
#define USER_STACK_BASE   (USER_STACK_TOP - USER_STACK_SIZE)
#define USER_STACK_GUARD  (USER_STACK_BASE - 4096ULL)

/* Negated errno values returned in rax on error. */
#define DIMON_EPERM       1
#define DIMON_ENOMEM      12
#define DIMON_EACCES      13
#define DIMON_EFAULT      14
#define DIMON_EEXIST      17
#define DIMON_EINVAL      22
#define DIMON_ENOSYS      38

#ifdef BAREMETAL
#include <stddef.h>
int process_spawn_flat(const char *name, const uint8_t *image, size_t code_bytes, size_t total_bytes);
#endif

#endif /* ARCH_X86_SYSCALL_H */
