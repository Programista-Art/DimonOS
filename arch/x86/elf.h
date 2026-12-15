#ifndef ARCH_X86_ELF_H
#define ARCH_X86_ELF_H

#include <stdint.h>
#include <stddef.h>
#include "mm.h"

/* Limits for hostile ELF64 validation (see docs/PHASE1C_ELF_LOADER_DESIGN.md). */
#define ELF_MAX_FILE_SIZE    (4u * 1024u * 1024u)
#define ELF_MAX_PHDRS        32u
#define ELF_MAX_LOAD_SEGS    16u
#define ELF_MAX_IMAGE_PAGES  16384ULL /* 64 MiB max ELF image (bounded further by process max_pages) */
#define ELF_MAX_RELA_BYTES   (64u * 1024u)

/* Auxiliary vector types (System V AMD64 ABI). */
#define AT_NULL              0ULL
#define AT_PHDR              3ULL
#define AT_PHNUM             5ULL
#define AT_PAGESZ            6ULL
#define AT_ENTRY             9ULL

/* Counter of ELF loads executed with hardware interrupts enabled (IF=1). */
extern volatile uint64_t g_elf_loads_with_if_enabled;

/* Validate and load a static PIE (ET_DYN) or static (ET_EXEC) x86_64 ELF64
 * binary into an empty user VmmAddressSpace, apply R_X86_64_RELATIVE
 * relocations, and build a 16-byte aligned guarded SysV AMD64 user stack
 * containing argc, argv, envp=NULL, and auxv.
 *
 * Reserves total mapped user pages (image + stack) against the global user
 * budget; on success sets *out_entry, *out_rsp, and *out_pages_mapped. On
 * failure releases any global budget reservation and returns a negative
 * DIMON_E* error code; callers must still call vmm_as_destroy(as). */
int elf64_load_image(VmmAddressSpace *as,
                     const uint8_t *buf, size_t buf_len,
                     const char *argv0,
                     uint64_t max_pages,
                     uint64_t *out_entry,
                     uint64_t *out_rsp,
                     uint64_t *out_pages_mapped);

#endif /* ARCH_X86_ELF_H */
