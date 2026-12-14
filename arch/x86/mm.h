#ifndef ARCH_X86_MM_H
#define ARCH_X86_MM_H

#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE        4096ULL
#define PAGE_MASK        (~(PAGE_SIZE - 1ULL))

#define KERNEL_VMA_BASE  0xFFFFFFFF80000000ULL
#define HHDM_VIRT_BASE   0xFFFF880000000000ULL
#define LFB_VIRT_BASE    0xFFFF900000000000ULL
#define KSTACK_VIRT_BASE 0xFFFFA00000000000ULL
#define KHEAP_VIRT_BASE  0xFFFFB00000000000ULL
#define KHEAP_MAX_SIZE   (64ULL * 1024ULL * 1024ULL)

#define PTE_PRESENT      (1ULL << 0)
#define PTE_WRITABLE     (1ULL << 1)
#define PTE_USER         (1ULL << 2)
#define PTE_PWT          (1ULL << 3)
#define PTE_PCD          (1ULL << 4)
#define PTE_PS           (1ULL << 7)
#define PTE_ADDR_MASK    0x000FFFFFFFFFF000ULL

#define MM_MAX_REGIONS   64

typedef struct {
    uint64_t addr;
    uint64_t len;
    uint32_t type; /* 1 = Multiboot2 available RAM */
} PhysMemRegion;

/* Physical frame allocator (bitmap over Multiboot2 memory map). */
void     pmm_init(const PhysMemRegion *regions, uint32_t count,
                  uint64_t mb_phys, uint32_t mb_size);
uint64_t pmm_alloc_frame(void);
void     pmm_free_frame(uint64_t phys_addr);
uint64_t pmm_free_frames(void);
uint64_t pmm_total_frames(void);

/* 4-level paging / virtual memory manager. */
void     vmm_init(uint64_t lfb_phys, uint64_t lfb_size,
                  const uintptr_t *guard_pages, size_t guard_count,
                  uintptr_t *out_lfb_virt);
int      vmm_map_page(uintptr_t virt, uint64_t phys, uint64_t flags);
void     vmm_unmap_page(uintptr_t virt);
uint64_t vmm_virt_to_phys(uintptr_t virt);

/* Guarded thread stack allocator (16 KiB stack with unmapped 4 KiB guard page below). */
void    *vmm_alloc_thread_stack(int slot, size_t stack_bytes);

/* Paged kernel heap backend for kmalloc/kfree. */
void    *vmm_heap_base(void);
size_t   vmm_heap_size(void);
size_t   vmm_heap_grow(size_t min_bytes);

#endif /* ARCH_X86_MM_H */
