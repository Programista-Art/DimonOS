#include "elf.h"
#include "syscall.h"
#include "../../dimon64.h"

/* Standard ELF64 definitions (x86_64 little-endian). */
#define EI_MAG0         0
#define EI_MAG1         1
#define EI_MAG2         2
#define EI_MAG3         3
#define EI_CLASS        4
#define EI_DATA         5
#define EI_VERSION      6
#define EI_OSABI        7
#define EI_ABIVERSION   8

#define ELFCLASS64      2
#define ELFDATA2LSB     1
#define EV_CURRENT      1
#define ELFOSABI_NONE   0
#define ELFOSABI_LINUX  3

#define ET_EXEC         2
#define ET_DYN          3
#define EM_X86_64       62

#define PT_NULL         0u
#define PT_LOAD         1u
#define PT_DYNAMIC      2u
#define PT_INTERP       3u
#define PT_NOTE         4u
#define PT_SHLIB        5u
#define PT_PHDR         6u
#define PT_TLS          7u
#define PT_GNU_EH_FRAME 0x6474e550u
#define PT_GNU_STACK    0x6474e551u
#define PT_GNU_RELRO    0x6474e552u
#define PT_GNU_PROPERTY 0x6474e553u

#define PF_X            0x1u
#define PF_W            0x2u
#define PF_R            0x4u

#define DT_NULL         0LL
#define DT_NEEDED       1LL
#define DT_PLTRELSZ     2LL
#define DT_RELA         7LL
#define DT_RELASZ       8LL
#define DT_RELAENT      9LL
#define DT_REL          17LL
#define DT_RELSZ        18LL
#define DT_TEXTREL      22LL
#define DT_JMPREL       23LL
#define DT_FLAGS        30LL
#define DT_RELRSZ       35LL
#define DT_RELR         36LL
#define DF_TEXTREL      0x4ULL

#define R_X86_64_RELATIVE 8u

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) Elf64_Phdr;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} __attribute__((packed)) Elf64_Dyn;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} __attribute__((packed)) Elf64_Rela;

_Static_assert(sizeof(Elf64_Ehdr) == 64, "Elf64_Ehdr must be 64 bytes");
_Static_assert(sizeof(Elf64_Phdr) == 56, "Elf64_Phdr must be 56 bytes");
_Static_assert(sizeof(Elf64_Dyn)  == 16, "Elf64_Dyn must be 16 bytes");
_Static_assert(sizeof(Elf64_Rela) == 24, "Elf64_Rela must be 24 bytes");

/* Compact validated PT_LOAD descriptor (24 bytes; 16 entries = 384 bytes).
 * Narrowing p_offset/p_filesz/p_memsz from uint64_t to uint32_t is lossless
 * because elf64_parse_validate() bounds p_offset and p_filesz by
 * ELF_MAX_FILE_SIZE (256 KiB) and p_memsz by ELF_MAX_IMAGE_PAGES * PAGE_SIZE
 * (1 MiB) before storing them here. */
_Static_assert((uint64_t)ELF_MAX_FILE_SIZE <= UINT32_MAX,
               "ElfLoadSeg uint32_t p_offset/p_filesz require ELF_MAX_FILE_SIZE <= UINT32_MAX");
_Static_assert(ELF_MAX_IMAGE_PAGES * PAGE_SIZE <= UINT32_MAX,
               "ElfLoadSeg uint32_t p_memsz requires ELF_MAX_IMAGE_PAGES * PAGE_SIZE <= UINT32_MAX");

typedef struct {
    uint64_t p_vaddr;
    uint32_t p_offset;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
} ElfLoadSeg;

typedef struct {
    uint64_t   load_bias;
    uint64_t   entry_va;
    uint64_t   at_phdr;
    uint64_t   total_pages;    /* image pages + stack pages */
    uint64_t   relro_vaddr;    /* runtime start VA of PT_GNU_RELRO (if has_relro) */
    uint64_t   relro_memsz;
    uint64_t   relro_seg_vaddr;/* runtime start VA of enclosing PT_LOAD segment */
    uint16_t   phnum;
    uint16_t   seg_count;
    uint16_t   has_relro;
    uint16_t   _pad16;
    uint32_t   rela_file_off;
    uint32_t   rela_count;
    ElfLoadSeg segs[ELF_MAX_LOAD_SEGS];
} ElfLoadPlan;

volatile uint64_t g_elf_loads_with_if_enabled = 0;

static uint64_t elf64_choose_pie_bias(void) {
    /* 28 bits of page-aligned PIE ASLR entropy in [4 GiB, 1028 GiB). */
    const uint64_t mask = (1ULL << USER_PIE_ASLR_BITS) - 1ULL;
    return USER_PIE_BIAS_MIN + ((arch_random_u64() & mask) * PAGE_SIZE);
}

static int is_allowed_phdr_type(uint32_t t) {
    switch (t) {
    case PT_NULL:
    case PT_LOAD:
    case PT_DYNAMIC:
    case PT_NOTE:
    case PT_PHDR:
    case PT_GNU_EH_FRAME:
    case PT_GNU_STACK:
    case PT_GNU_RELRO:
    case PT_GNU_PROPERTY:
        return 1;
    default:
        return 0;
    }
}

static int as_write_bytes(const VmmAddressSpace *as, uint64_t va, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        uint64_t cur = va + done;
        if (cur < va) return -DIMON_EINVAL;
        uint64_t pte = vmm_as_query_pte(as, (uintptr_t)(cur & PAGE_MASK));
        if (!(pte & PTE_PRESENT) || !(pte & PTE_WRITABLE) || !(pte & PTE_USER)) {
            return -DIMON_EACCES;
        }
        uint64_t pa = pte & PTE_ADDR_MASK;
        uint8_t *hh = (uint8_t *)vmm_phys_to_hhdm(pa);
        if (!hh) return -DIMON_ENOMEM;
        size_t off = (size_t)(cur & (PAGE_SIZE - 1ULL));
        size_t chunk = (size_t)PAGE_SIZE - off;
        if (chunk > len - done) chunk = len - done;
        memcpy(hh + off, s + done, chunk);
        done += chunk;
    }
    return 0;
}

static int elf64_validate_dynamic(const uint8_t *buf, size_t buf_len,
                                  uint64_t dyn_off, uint64_t dyn_filesz,
                                  ElfLoadPlan *plan) {
    if (dyn_off > buf_len || dyn_filesz > buf_len - dyn_off ||
        dyn_filesz < sizeof(Elf64_Dyn) || (dyn_filesz % sizeof(Elf64_Dyn)) != 0) {
        return -DIMON_ENOEXEC;
    }

    int has_rela = 0, has_relasz = 0, has_relaent = 0;
    uint64_t rela_va = 0, rela_sz = 0, rela_ent = 0;
    size_t dyn_count = (size_t)(dyn_filesz / sizeof(Elf64_Dyn));

    for (size_t i = 0; i < dyn_count; i++) {
        Elf64_Dyn d;
        memcpy(&d, buf + dyn_off + i * sizeof(Elf64_Dyn), sizeof(d));
        if (d.d_tag == DT_NULL) break;

        switch (d.d_tag) {
        case DT_NEEDED:
        case DT_JMPREL:
        case DT_REL:
        case DT_RELR:
            return -DIMON_ENOEXEC;
        case DT_PLTRELSZ:
        case DT_RELSZ:
        case DT_RELRSZ:
            if (d.d_val != 0) return -DIMON_ENOEXEC;
            break;
        case DT_TEXTREL:
            return -DIMON_EACCES;
        case DT_FLAGS:
            if (d.d_val & DF_TEXTREL) return -DIMON_EACCES;
            break;
        case DT_RELA:
            has_rela = 1;
            rela_va = d.d_val;
            break;
        case DT_RELASZ:
            has_relasz = 1;
            rela_sz = d.d_val;
            break;
        case DT_RELAENT:
            has_relaent = 1;
            rela_ent = d.d_val;
            break;
        default:
            break;
        }
    }

    if (!has_rela && (!has_relasz || rela_sz == 0)) {
        plan->rela_file_off = 0;
        plan->rela_count = 0;
        return 0;
    }
    if (has_rela && !has_relasz) return -DIMON_ENOEXEC;
    if (rela_sz == 0) {
        plan->rela_file_off = 0;
        plan->rela_count = 0;
        return 0;
    }
    if (!has_rela || !has_relaent || rela_ent != sizeof(Elf64_Rela)) {
        return -DIMON_ENOEXEC;
    }
    if (rela_sz > ELF_MAX_RELA_BYTES || (rela_sz % sizeof(Elf64_Rela)) != 0) {
        return -DIMON_ENOEXEC;
    }

    /* Translate link-time virtual range [rela_va, rela_va + rela_sz) through
     * a file-backed PT_LOAD segment into a verified file offset inside buf. */
    int found_file_off = 0;
    uint64_t rela_file_off = 0;
    for (uint16_t i = 0; i < plan->seg_count; i++) {
        const ElfLoadSeg *s = &plan->segs[i];
        if (rela_va >= s->p_vaddr) {
            uint64_t delta = rela_va - s->p_vaddr;
            if (delta <= s->p_filesz && rela_sz <= (uint64_t)s->p_filesz - delta) {
                rela_file_off = (uint64_t)s->p_offset + delta;
                found_file_off = 1;
                break;
            }
        }
    }
    if (!found_file_off || rela_file_off > buf_len || rela_sz > buf_len - rela_file_off) {
        return -DIMON_ENOEXEC;
    }

    /* Pre-validate EVERY relocation entry before allocating/mapping any page. */
    uint32_t count = (uint32_t)(rela_sz / sizeof(Elf64_Rela));
    for (uint32_t i = 0; i < count; i++) {
        Elf64_Rela r;
        memcpy(&r, buf + rela_file_off + (size_t)i * sizeof(Elf64_Rela), sizeof(r));
        uint32_t r_type = (uint32_t)(r.r_info & 0xFFFFFFFFULL);
        uint32_t r_sym  = (uint32_t)(r.r_info >> 32);
        if (r_type != R_X86_64_RELATIVE || r_sym != 0) {
            return -DIMON_ENOEXEC;
        }
        if (r.r_offset > UINT64_MAX - plan->load_bias) {
            return -DIMON_EACCES;
        }
        uint64_t target_va = plan->load_bias + r.r_offset;
        if (target_va > UINT64_MAX - 8ULL) {
            return -DIMON_EACCES;
        }

        int in_writable = 0;
        for (uint16_t j = 0; j < plan->seg_count; j++) {
            const ElfLoadSeg *s = &plan->segs[j];
            uint64_t sv = plan->load_bias + s->p_vaddr;
            uint64_t se = sv + (uint64_t)s->p_memsz;
            if (target_va >= sv && target_va + 8ULL <= se) {
                if (s->p_flags & PF_W) in_writable = 1;
                break;
            }
        }
        if (!in_writable) {
            return -DIMON_EACCES;
        }
    }

    plan->rela_file_off = (uint32_t)rela_file_off;
    plan->rela_count = count;
    return 0;
}

static int elf64_parse_validate(const uint8_t *buf, size_t buf_len,
                                uint64_t max_pages, ElfLoadPlan *plan) {
    memset(plan, 0, sizeof(*plan));
    if (!buf || buf_len < sizeof(Elf64_Ehdr) || buf_len > ELF_MAX_FILE_SIZE) {
        return -DIMON_ENOEXEC;
    }

    Elf64_Ehdr eh;
    memcpy(&eh, buf, sizeof(eh));

    if (eh.e_ident[EI_MAG0] != 0x7Fu || eh.e_ident[EI_MAG1] != 'E' ||
        eh.e_ident[EI_MAG2] != 'L'   || eh.e_ident[EI_MAG3] != 'F') {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_ident[EI_VERSION] != EV_CURRENT) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_ident[EI_OSABI] != ELFOSABI_NONE && eh.e_ident[EI_OSABI] != ELFOSABI_LINUX) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_ident[EI_ABIVERSION] != 0) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_type != ET_DYN && eh.e_type != ET_EXEC) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_machine != EM_X86_64 || eh.e_version != EV_CURRENT) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_ehsize != sizeof(Elf64_Ehdr) || eh.e_phentsize != sizeof(Elf64_Phdr)) {
        return -DIMON_ENOEXEC;
    }
    if (eh.e_phnum == 0 || eh.e_phnum > ELF_MAX_PHDRS) {
        return -DIMON_ENOEXEC;
    }

    uint64_t phdr_bytes = (uint64_t)eh.e_phnum * (uint64_t)sizeof(Elf64_Phdr);
    if (eh.e_phoff < sizeof(Elf64_Ehdr) || eh.e_phoff > buf_len ||
        phdr_bytes > buf_len - eh.e_phoff) {
        return -DIMON_ENOEXEC;
    }

    plan->load_bias = (eh.e_type == ET_DYN) ? elf64_choose_pie_bias() : 0ULL;
    plan->phnum = eh.e_phnum;

    int has_dynamic = 0;
    uint64_t dyn_off = 0, dyn_filesz = 0;
    uint64_t total_pages = 0;
    const uint64_t stack_pages = USER_STACK_SIZE / PAGE_SIZE;

    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        memcpy(&ph, buf + eh.e_phoff + (size_t)i * sizeof(Elf64_Phdr), sizeof(ph));

        if (!is_allowed_phdr_type(ph.p_type)) {
            return -DIMON_ENOEXEC;
        }
        if (ph.p_type == PT_GNU_STACK) {
            if (ph.p_flags & PF_X) return -DIMON_EACCES;
            continue;
        }
        if (ph.p_type == PT_GNU_RELRO) {
            if (plan->has_relro) return -DIMON_ENOEXEC;
            if (ph.p_memsz > 0) {
                if (ph.p_vaddr > UINT64_MAX - plan->load_bias) return -DIMON_EINVAL;
                uint64_t rstart = plan->load_bias + ph.p_vaddr;
                if (ph.p_memsz > UINT64_MAX - rstart) return -DIMON_EINVAL;
                uint64_t rend = rstart + ph.p_memsz;
                if (rstart < USER_VA_MIN || rend > USER_IMAGE_MAX || rend < rstart) {
                    return -DIMON_EINVAL;
                }
                plan->has_relro   = 1;
                plan->relro_vaddr = rstart;
                plan->relro_memsz = ph.p_memsz;
            }
            continue;
        }
        if (ph.p_type == PT_DYNAMIC) {
            if (has_dynamic) return -DIMON_ENOEXEC;
            has_dynamic = 1;
            dyn_off = ph.p_offset;
            dyn_filesz = ph.p_filesz;
            continue;
        }
        if (ph.p_type != PT_LOAD) {
            continue;
        }

        if (plan->seg_count >= ELF_MAX_LOAD_SEGS) {
            return -DIMON_ENOEXEC;
        }
        if (ph.p_filesz > ph.p_memsz) {
            return -DIMON_ENOEXEC;
        }
        if (ph.p_offset > buf_len || ph.p_filesz > buf_len - ph.p_offset) {
            return -DIMON_ENOEXEC;
        }

        /* Enforce page congruence (p_offset % 4096 == p_vaddr % 4096) and p_align congruence. */
        if ((ph.p_offset & (PAGE_SIZE - 1ULL)) != (ph.p_vaddr & (PAGE_SIZE - 1ULL))) {
            return -DIMON_ENOEXEC;
        }
        if (ph.p_align > 1ULL) {
            if ((ph.p_align & (ph.p_align - 1ULL)) != 0ULL) {
                return -DIMON_ENOEXEC;
            }
            if ((ph.p_offset & (ph.p_align - 1ULL)) != (ph.p_vaddr & (ph.p_align - 1ULL))) {
                return -DIMON_ENOEXEC;
            }
        }

        /* Validate segment permissions and enforce strict W^X. */
        if ((ph.p_flags & ~(PF_R | PF_W | PF_X)) != 0) {
            return -DIMON_ENOEXEC;
        }
        if (!(ph.p_flags & PF_R)) {
            return -DIMON_EACCES;
        }
        if ((ph.p_flags & PF_W) && (ph.p_flags & PF_X)) {
            return -DIMON_EACCES;
        }

        /* Overflow-free user virtual address & page-range bounds. */
        if (ph.p_vaddr > UINT64_MAX - plan->load_bias) {
            return -DIMON_EINVAL;
        }
        uint64_t vaddr = plan->load_bias + ph.p_vaddr;
        if (ph.p_memsz == 0) {
            /* GNU ld can emit an empty 0-byte PT_LOAD (e.g. empty .rodata/.eh_frame).
             * Flags, congruence, and user VA bounds are still validated above; skip mapping 0 pages. */
            if (vaddr < USER_VA_MIN || vaddr > USER_IMAGE_MAX) {
                return -DIMON_EINVAL;
            }
            continue;
        }
        if (ph.p_memsz > UINT64_MAX - vaddr) {
            return -DIMON_EINVAL;
        }
        uint64_t vend = vaddr + ph.p_memsz;
        if (vend > UINT64_MAX - (PAGE_SIZE - 1ULL)) {
            return -DIMON_EINVAL;
        }
        uint64_t page_start = vaddr & PAGE_MASK;
        uint64_t page_end   = (vend + (PAGE_SIZE - 1ULL)) & PAGE_MASK;
        if (page_start < USER_VA_MIN || page_end > USER_IMAGE_MAX || page_end <= page_start) {
            return -DIMON_EINVAL;
        }

        /* Reject overlapping PT_LOAD virtual page ranges. */
        for (uint16_t j = 0; j < plan->seg_count; j++) {
            const ElfLoadSeg *prev = &plan->segs[j];
            uint64_t pv = plan->load_bias + prev->p_vaddr;
            uint64_t pstart = pv & PAGE_MASK;
            uint64_t pend   = (pv + (uint64_t)prev->p_memsz + (PAGE_SIZE - 1ULL)) & PAGE_MASK;
            if (page_start < pend && pstart < page_end) {
                return -DIMON_ENOEXEC;
            }
        }

        uint64_t seg_pages = (page_end - page_start) / PAGE_SIZE;
        if (seg_pages > ELF_MAX_IMAGE_PAGES || total_pages > ELF_MAX_IMAGE_PAGES - seg_pages) {
            return -DIMON_ENOMEM;
        }
        total_pages += seg_pages;
        if (total_pages > max_pages || stack_pages > max_pages - total_pages) {
            return -DIMON_ENOMEM;
        }

        ElfLoadSeg *dst = &plan->segs[plan->seg_count++];
        dst->p_vaddr  = ph.p_vaddr;
        dst->p_offset = (uint32_t)ph.p_offset;
        dst->p_filesz = (uint32_t)ph.p_filesz;
        dst->p_memsz  = (uint32_t)ph.p_memsz;
        dst->p_flags  = ph.p_flags;
    }

    if (plan->seg_count == 0) {
        return -DIMON_ENOEXEC;
    }
    plan->total_pages = total_pages + stack_pages;

    /* Validate entry point lies inside file-backed bytes of an executable PT_LOAD. */
    if (eh.e_entry > UINT64_MAX - plan->load_bias) {
        return -DIMON_ENOEXEC;
    }
    uint64_t entry_va = plan->load_bias + eh.e_entry;
    int entry_ok = 0;
    for (uint16_t i = 0; i < plan->seg_count; i++) {
        const ElfLoadSeg *s = &plan->segs[i];
        uint64_t sv = plan->load_bias + s->p_vaddr;
        if ((s->p_flags & PF_X) && entry_va >= sv && entry_va < sv + (uint64_t)s->p_filesz) {
            entry_ok = 1;
            break;
        }
    }
    if (!entry_ok) {
        return -DIMON_ENOEXEC;
    }
    plan->entry_va = entry_va;

    /* Compute AT_PHDR if the program header table lies inside a PT_LOAD segment. */
    plan->at_phdr = 0;
    for (uint16_t i = 0; i < plan->seg_count; i++) {
        const ElfLoadSeg *s = &plan->segs[i];
        if (eh.e_phoff >= s->p_offset) {
            uint64_t delta = eh.e_phoff - (uint64_t)s->p_offset;
            if (delta <= s->p_filesz && phdr_bytes <= (uint64_t)s->p_filesz - delta) {
                plan->at_phdr = (plan->load_bias + s->p_vaddr) + delta;
                break;
            }
        }
    }

    if (has_dynamic) {
        int drc = elf64_validate_dynamic(buf, buf_len, dyn_off, dyn_filesz, plan);
        if (drc != 0) return drc;
    }

    if (plan->has_relro) {
        /* Validate PT_GNU_RELRO lies completely within a PT_LOAD segment. */
        int found = 0;
        uint64_t rstart = plan->relro_vaddr;
        uint64_t rend   = rstart + plan->relro_memsz;
        for (uint16_t i = 0; i < plan->seg_count; i++) {
            const ElfLoadSeg *s = &plan->segs[i];
            uint64_t sv = plan->load_bias + s->p_vaddr;
            uint64_t se = sv + (uint64_t)s->p_memsz;
            if (rstart >= sv && rend <= se) {
                plan->relro_seg_vaddr = sv;
                found = 1;
                break;
            }
        }
        if (!found) return -DIMON_ENOEXEC;
    }

    return 0;
}

static int elf64_map_segments(VmmAddressSpace *as, const uint8_t *buf, const ElfLoadPlan *plan) {
    for (uint16_t i = 0; i < plan->seg_count; i++) {
        const ElfLoadSeg *s = &plan->segs[i];
        uint64_t vaddr      = plan->load_bias + s->p_vaddr;
        uint64_t file_end   = vaddr + (uint64_t)s->p_filesz;
        uint64_t page_start = vaddr & PAGE_MASK;
        uint64_t page_end   = (vaddr + (uint64_t)s->p_memsz + (PAGE_SIZE - 1ULL)) & PAGE_MASK;

        uint64_t pte_flags = PTE_OWNED;
        if (s->p_flags & PF_W) {
            pte_flags |= PTE_WRITABLE | PTE_NX;
        } else if (!(s->p_flags & PF_X)) {
            pte_flags |= PTE_NX;
        }

        for (uint64_t va = page_start; va < page_end; va += PAGE_SIZE) {
            uint64_t pa = pmm_alloc_frame();
            if (!pa) return -DIMON_ENOMEM;
            uint8_t *hh = (uint8_t *)vmm_phys_to_hhdm(pa);
            if (!hh) {
                pmm_free_frame(pa);
                return -DIMON_ENOMEM;
            }
            /* Zero full page first so partial leading bytes and BSS tail are guaranteed 0. */
            memset(hh, 0, PAGE_SIZE);

            uint64_t cstart = (va > vaddr) ? va : vaddr;
            uint64_t cend   = (va + PAGE_SIZE < file_end) ? (va + PAGE_SIZE) : file_end;
            if (cstart < cend) {
                size_t dst_off = (size_t)(cstart - va);
                size_t src_off = (size_t)s->p_offset + (size_t)(cstart - vaddr);
                memcpy(hh + dst_off, buf + src_off, (size_t)(cend - cstart));
            }

            if (vmm_as_map_user_page(as, (uintptr_t)va, pa, pte_flags) != 0) {
                pmm_free_frame(pa);
                return -DIMON_ENOMEM;
            }
        }
    }
    return 0;
}

static int elf64_apply_relocs(const VmmAddressSpace *as, const uint8_t *buf, const ElfLoadPlan *plan) {
    for (uint32_t i = 0; i < plan->rela_count; i++) {
        Elf64_Rela r;
        memcpy(&r, buf + plan->rela_file_off + (size_t)i * sizeof(Elf64_Rela), sizeof(r));
        uint64_t target_va = plan->load_bias + r.r_offset;
        uint64_t value     = plan->load_bias + (uint64_t)r.r_addend;
        int rc = as_write_bytes(as, target_va, &value, sizeof(value));
        if (rc != 0) return rc;
    }
    return 0;
}

static int elf64_apply_relro(VmmAddressSpace *as, const ElfLoadPlan *plan) {
    if (!plan->has_relro || plan->relro_memsz == 0) return 0;
    uint64_t rstart = plan->relro_vaddr;
    uint64_t rend   = rstart + plan->relro_memsz;

    /* If RELRO starts at the exact beginning of its PT_LOAD segment, preceding bytes on
     * the first page are zero padding and safe to make read-only; otherwise round up to
     * avoid write-protecting non-RELRO writable data below rstart. Always round rend down
     * so mutable .data/.bss starting mid-page stays writable. */
    uint64_t ro_start = (rstart == plan->relro_seg_vaddr)
                        ? (rstart & PAGE_MASK)
                        : ((rstart + PAGE_SIZE - 1ULL) & PAGE_MASK);
    uint64_t ro_end   = rend & PAGE_MASK;

    for (uint64_t va = ro_start; va < ro_end; va += PAGE_SIZE) {
        if (vmm_as_protect_user_page(as, (uintptr_t)va, PTE_NX) != 0) {
            return -DIMON_EACCES;
        }
    }
    return 0;
}

static int elf64_setup_stack(VmmAddressSpace *as, const ElfLoadPlan *plan,
                             const char *argv0, uint64_t *out_rsp) {
    /* Randomize user stack top with 28 bits of page-aligned ASLR entropy inside
     * [USER_STACK_REGION_TOP - 1 TiB, USER_STACK_REGION_TOP], leaving a 4 KiB
     * unmapped guard page directly below stack_base and top canonical guard above. */
    const uint64_t stack_mask = (1ULL << USER_STACK_ASLR_BITS) - 1ULL;
    uint64_t stack_top  = USER_STACK_REGION_TOP - ((arch_random_u64() & stack_mask) * PAGE_SIZE);
    uint64_t stack_base = stack_top - USER_STACK_SIZE;

    const size_t stack_pages = (size_t)(USER_STACK_SIZE / PAGE_SIZE);
    for (size_t p = 0; p < stack_pages; p++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) return -DIMON_ENOMEM;
        void *hh = vmm_phys_to_hhdm(pa);
        if (!hh) {
            pmm_free_frame(pa);
            return -DIMON_ENOMEM;
        }
        memset(hh, 0, PAGE_SIZE);
        if (vmm_as_map_user_page(as, (uintptr_t)(stack_base + (uint64_t)p * PAGE_SIZE),
                                 pa, PTE_WRITABLE | PTE_NX | PTE_OWNED) != 0) {
            pmm_free_frame(pa);
            return -DIMON_ENOMEM;
        }
    }

    const char *a0 = (argv0 && argv0[0]) ? argv0 : "user";
    size_t a0_len = strlen(a0) + 1u;
    if (a0_len > DIMON_SPAWN_PATH_MAX) {
        return -DIMON_ENAMETOOLONG;
    }

    uint64_t sp = stack_top - (uint64_t)a0_len;
    uint64_t argv0_va = sp;
    int rc = as_write_bytes(as, argv0_va, a0, a0_len);
    if (rc != 0) return rc;

    /* Align down to 16 bytes; frame is 14 qwords (112 bytes = 7 * 16), keeping
     * initial %rsp strictly 16-byte aligned per the System V AMD64 ABI. */
    sp &= ~15ULL;
    uint64_t frame[14];
    frame[0]  = 1ULL;                 /* argc = 1 */
    frame[1]  = argv0_va;             /* argv[0] */
    frame[2]  = 0ULL;                 /* argv[1] = NULL */
    frame[3]  = 0ULL;                 /* envp[0] = NULL */
    frame[4]  = AT_PHDR;
    frame[5]  = plan->at_phdr;
    frame[6]  = AT_PHNUM;
    frame[7]  = (uint64_t)plan->phnum;
    frame[8]  = AT_PAGESZ;
    frame[9]  = PAGE_SIZE;
    frame[10] = AT_ENTRY;
    frame[11] = plan->entry_va;
    frame[12] = AT_NULL;
    frame[13] = 0ULL;

    sp -= sizeof(frame);
    rc = as_write_bytes(as, sp, frame, sizeof(frame));
    if (rc != 0) return rc;

    *out_rsp = sp;
    return 0;
}

int elf64_load_image(VmmAddressSpace *as,
                     const uint8_t *buf, size_t buf_len,
                     const char *argv0,
                     uint64_t max_pages,
                     uint64_t *out_entry,
                     uint64_t *out_rsp,
                     uint64_t *out_pages_mapped) {
    if (!as || !out_entry || !out_rsp || !out_pages_mapped) return -DIMON_EINVAL;

    uint64_t rflags = 0;
    __asm__ volatile("pushfq\n\tpopq %0" : "=r"(rflags));
    if (rflags & (1ULL << 9)) {
        __atomic_add_fetch(&g_elf_loads_with_if_enabled, 1ULL, __ATOMIC_RELAXED);
    }

    ElfLoadPlan plan;
    int rc = elf64_parse_validate(buf, buf_len, max_pages, &plan);
    if (rc != 0) return rc;

    if (mm_user_budget_reserve(plan.total_pages) != 0) {
        return -DIMON_ENOMEM;
    }

    rc = elf64_map_segments(as, buf, &plan);
    if (rc != 0) {
        mm_user_budget_release(plan.total_pages);
        return rc;
    }

    rc = elf64_apply_relocs(as, buf, &plan);
    if (rc != 0) {
        mm_user_budget_release(plan.total_pages);
        return rc;
    }

    rc = elf64_apply_relro(as, &plan);
    if (rc != 0) {
        mm_user_budget_release(plan.total_pages);
        return rc;
    }

    uint64_t user_rsp = 0;
    rc = elf64_setup_stack(as, &plan, argv0, &user_rsp);
    if (rc != 0) {
        mm_user_budget_release(plan.total_pages);
        return rc;
    }

    *out_entry        = plan.entry_va;
    *out_rsp          = user_rsp;
    *out_pages_mapped = plan.total_pages;
    return 0;
}
