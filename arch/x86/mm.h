#ifndef ARCH_X86_MM_H
#define ARCH_X86_MM_H

#include <stdint.h>
#include <stddef.h>
#include "../../lock.h"

#define PAGE_SIZE        4096ULL
#define PAGE_MASK        (~(PAGE_SIZE - 1ULL))

#define USER_VA_MIN      0x0000000000001000ULL
#define USER_VA_MAX      0x0000800000000000ULL

#define KERNEL_VMA_BASE  0xFFFFFFFF80000000ULL
#define HHDM_VIRT_BASE   0xFFFF880000000000ULL
#define MMIO_VIRT_BASE   0xFFFF900000000000ULL
#define MMIO_VIRT_SIZE   (512ULL * 1024ULL * 1024ULL)
#define MMIO_MAX_SINGLE  (64ULL * 1024ULL * 1024ULL)
#define LFB_VIRT_BASE    MMIO_VIRT_BASE
#define KSTACK_VIRT_BASE 0xFFFFA00000000000ULL
#define KHEAP_VIRT_BASE  0xFFFFB00000000000ULL
#define KHEAP_MAX_SIZE   (64ULL * 1024ULL * 1024ULL)
#define NAPP_VIRT_BASE     0xFFFFC00000000000ULL
#define NAPP_MAX_SIZE      (256ULL * 1024ULL)
#define NAPP_MAX_CODE_SIZE NAPP_MAX_SIZE

#define PTE_PRESENT      (1ULL << 0)
#define PTE_WRITABLE     (1ULL << 1)
#define PTE_USER         (1ULL << 2)
#define PTE_PWT          (1ULL << 3)
#define PTE_PCD          (1ULL << 4)
#define PTE_PS           (1ULL << 7) /* Bit 7 on 2 MiB PDE / 1 GiB PDPTE */
#define PTE_PAT          (1ULL << 7) /* Bit 7 on 4 KiB leaf PTE (indexes PAT[4..7]) */
#define PTE_OWNED        (1ULL << 9) /* OS bit 9: frame owned by address space, freed on destroy */
#define PTE_NX           (1ULL << 63)
#define PTE_ADDR_MASK    0x000FFFFFFFFFF000ULL

#define MSR_IA32_PAT       0x00000277u
/* PAT[0]=WB(06), PAT[1]=WT(04), PAT[2]=UC-(07), PAT[3]=UC(00),
 * PAT[4]=WC(01), PAT[5]=WC(01), PAT[6]=UC(00),  PAT[7]=UC(00). */
#define MSR_IA32_PAT_VALUE 0x0000010100070406ULL

typedef enum {
    VMM_CACHE_UC = 0, /* Strongly Uncacheable: PAT[3] (PTE_PCD | PTE_PWT) */
    VMM_CACHE_WC = 1  /* Write-Combining:      PAT[4] (PTE_PAT)           */
} VmmCacheType;

#define MM_MAX_REGIONS   128

typedef struct {
    uint64_t addr;
    uint64_t len;
    uint32_t type; /* 1 = Multiboot2 available RAM */
} PhysMemRegion;

/* Physical frame allocator (dynamic bitmap over Multiboot2 memory map, supports > 4 GiB). */
void     pmm_init(const PhysMemRegion *regions, uint32_t count,
                  uint64_t mb_phys, uint32_t mb_size);
uint64_t pmm_alloc_frame(void);
uint64_t pmm_alloc_frame_range(uint64_t min_phys, uint64_t max_phys);
void     pmm_free_frame(uint64_t phys_addr);
void     pmm_quarantine_frame(uint64_t phys_addr);
uint64_t pmm_quarantined_frames(void);
int      pmm_is_frame_quarantined(uint64_t phys_addr);
uint64_t pmm_free_frames(void);
uint64_t pmm_total_frames(void);
uint64_t pmm_max_phys(void);
uint64_t pmm_ap_trampoline_phys(void);

/* 4-level paging / virtual memory manager (with NX and W^X enforcement). */
void     vmm_init(uint64_t lfb_phys, uint64_t lfb_size,
                  const uintptr_t *guard_pages, size_t guard_count,
                  uintptr_t *out_lfb_virt);
int      vmm_map_page(uintptr_t virt, uint64_t phys, uint64_t flags);
void     vmm_unmap_page(uintptr_t virt);
uint64_t vmm_virt_to_phys(uintptr_t virt);
uint64_t vmm_query_pte(uintptr_t virt);
uint64_t vmm_hhdm_size(void);
void    *vmm_phys_to_hhdm(uint64_t phys_addr);
int      vmm_hhdm_range_mapped(uint64_t phys_addr, size_t len);
int      vmm_phys_intersects_ram(uint64_t phys_addr, uint64_t len);
void    *vmm_map_mmio(uint64_t phys, size_t size, VmmCacheType cache_type);
int      vmm_unmap_mmio(void *va, size_t size);
int      vmm_pat_supported(void);
uint64_t vmm_pat_msr_value(void);
void     vmm_print_region_summary(void);
#ifdef DIMON_SELFTEST
uint32_t vmm_hhdm_span_count(void);
int      vmm_hhdm_get_span(uint32_t idx, uint64_t *out_start, uint64_t *out_end);
#endif

/* Guarded thread stack allocator (16 KiB RW+NX stack with unmapped 4 KiB guard page below). */
void    *vmm_alloc_thread_stack(int slot, size_t stack_bytes);
void     vmm_free_thread_stack(int slot);

/* Permanent guarded stack allocator for AP kernel and IST stacks (RW+NX + 4 KiB guard below). */
void    *vmm_alloc_guarded_stack(size_t stack_bytes, uintptr_t *out_guard_va);

/* Create a separate temporary PML4 below 4 GiB for AP startup: identity-maps ONLY
 * the single 4 KiB trampoline page (R-X) plus copies kernel PML4[256..511].
 * Never modifies the master kernel PML4 (PML4[0] remains unmapped). */
uint64_t vmm_create_trampoline_pml4(uint64_t tramp_phys);

/* Paged kernel heap backend for kmalloc/kfree (RW+NX). */
void    *vmm_heap_base(void);
size_t   vmm_heap_size(void);
size_t   vmm_heap_grow(size_t min_bytes);

/* Dedicated W^X NAPP64 region: mapped RW+NX during copy, then RX code + RW+NX data (never RWX). */
void    *vmm_napp_begin_load(size_t image_size);
int      vmm_napp_finish_load(size_t code_bytes, size_t image_size);
void     vmm_napp_unload(void);

/* Per-process address spaces: shared kernel half (PML4[256..511]), private user half (PML4[0..255]).
 * - vmm_as_map_user_page() strictly validates user VA range, alignment, allowed flags, W^X (rejects RWX),
 *   and refuses overwriting an already-mapped page. Pass PTE_OWNED if the address space owns the frame;
 *   omit PTE_OWNED for shared, borrowed, or MMIO frames.
 * - vmm_as_unmap_user_page() unmaps the leaf PTE and returns its physical frame in out_phys without freeing it.
 * - vmm_as_destroy() rejects the kernel address space and the currently active CR3; it frees only leaf frames
 *   marked PTE_OWNED plus all user PT/PD/PDPT/PML4 frames while leaving PML4[256..511] untouched. */
typedef struct {
    uint64_t pml4_phys;
    int      is_kernel;
    uint64_t mapped_pages; /* count of currently mapped user leaf pages (image + stack + anon) */
    uint64_t active_cpus;  /* bitmask of CPUs where this AS is or was loaded in CR3 (atomic) */
    SpinLock lock;         /* LOCK_RANK_VMM_AS: serializes page table edits in this AS */
} VmmAddressSpace;

VmmAddressSpace *vmm_kernel_as(void);
uint64_t vmm_current_cr3(void);
int      vmm_as_create(VmmAddressSpace *out_as);
int      vmm_as_destroy(VmmAddressSpace *as);
int      vmm_as_switch(const VmmAddressSpace *as);
int      vmm_as_map_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t phys, uint64_t flags);
int      vmm_as_protect_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t new_flags);
int      vmm_as_unmap_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t *out_phys);
uint64_t vmm_as_query_pte(const VmmAddressSpace *as, uintptr_t virt);

/* Cross-CPU TLB shootdown (vector APIC_VEC_IPI_TLB = 0xF1).
 * - as == NULL or as->is_kernel: targets all online CPUs except self.
 * - user as: targets as->active_cpus & online_mask & ~(1ULL << self).
 * - pages == 0 or pages > TLB_SHOOTDOWN_FULL_THRESHOLD: full flush (CR3 reload or CR4.PGE toggle).
 * - is_global != 0: uses invlpg (small) or CR4.PGE toggle (full), never bare CR3 reload. */
#define TLB_SHOOTDOWN_FULL_THRESHOLD 16u
void     vmm_tlb_init(void);
int      vmm_tlb_shootdown(VmmAddressSpace *as, uintptr_t start_va, size_t pages, int is_global);
void     vmm_tlb_poll_local(void);
uint64_t vmm_tlb_shootdown_count(void);
uint64_t vmm_tlb_ack_timeout_count(void);
uint64_t vmm_tlb_lock_timeout_count(void);
uint64_t vmm_tlb_ipi_retry_count(void);
#ifdef DIMON_SELFTEST
void     vmm_tlb_selftest_set_inject(int mode);
#endif

/* Hardware entropy source (RDSEED -> RDRAND -> weak TSC-mixed PRNG fallback). */
uint64_t arch_random_u64(void);

/* Global user physical page budget (reserves kernel RAM headroom across all user processes). */
int      mm_user_budget_reserve(uint64_t pages);
void     mm_user_budget_release(uint64_t pages);
uint64_t mm_user_global_pages(void);
uint64_t mm_user_global_max_pages(void);
void     mm_set_user_global_max_pages(uint64_t max_pages);

/* SMAP-safe user/kernel memory copies with range checks and .ex_table fault recovery. */
int      copy_from_user(void *dst, const void *user_src, size_t len);
int      copy_to_user(void *user_dst, const void *src, size_t len);

#endif /* ARCH_X86_MM_H */
