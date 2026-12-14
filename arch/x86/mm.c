#include "mm.h"
#include "io.h"
#include <stdint.h>
#include <stddef.h>

void *memset(void *s, int c, size_t n);
void  serial_printf(const char *fmt, ...);

/* Linker-provided kernel physical & virtual boundaries */
extern uint8_t _kernel_phys_start[];
extern uint8_t _kernel_phys_end[];
extern uint8_t _kernel_vma_start[];
extern uint8_t _kernel_vma_end[];
extern uint8_t _text_start[];
extern uint8_t _text_end[];
extern uint8_t _rodata_start[];
extern uint8_t _rodata_end[];

/* ---------------- Physical Frame Allocator (PMM) ----------------
 * Supports up to 4 GiB physical RAM via a 128 KiB bitmap (1 bit per 4 KiB frame).
 * Bit = 1 -> reserved/allocated; Bit = 0 -> free. */
#define PMM_MAX_PHYS   (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define PMM_MAX_FRAMES (PMM_MAX_PHYS / PAGE_SIZE)
#define PMM_BMP_BYTES  (PMM_MAX_FRAMES / 8ULL)

static uint8_t  g_pmm_bmp[PMM_BMP_BYTES];
static uint64_t g_pmm_max_frame   = 0;
static uint64_t g_pmm_total_free  = 0;
static uint64_t g_pmm_total_ram   = 0;
static uint64_t g_pmm_next_hint   = 256; /* start searching at 1 MiB */

/* Offset from physical address to kernel-accessible virtual address:
 * 0 before CR3 switches (boot identity map), HHDM_VIRT_BASE after. */
static uint64_t g_phys_map_offset = 0;

static inline void *phys_to_virt(uint64_t phys) {
    return (void *)(uintptr_t)(phys + g_phys_map_offset);
}

static inline int bmp_test(uint64_t frame) {
    return (g_pmm_bmp[frame >> 3] >> (frame & 7u)) & 1;
}

static inline void bmp_set(uint64_t frame) {
    if (frame >= PMM_MAX_FRAMES) return;
    if (!bmp_test(frame)) {
        g_pmm_bmp[frame >> 3] |= (uint8_t)(1u << (frame & 7u));
        if (g_pmm_total_free > 0) g_pmm_total_free--;
    }
}

static inline void bmp_clear(uint64_t frame) {
    if (frame >= PMM_MAX_FRAMES) return;
    if (bmp_test(frame)) {
        g_pmm_bmp[frame >> 3] &= (uint8_t)~(1u << (frame & 7u));
        g_pmm_total_free++;
    }
}

static void pmm_mark_range_used(uint64_t start, uint64_t end) {
    if (end <= start) return;
    uint64_t f0 = start / PAGE_SIZE;
    uint64_t f1 = (end + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (f1 > PMM_MAX_FRAMES) f1 = PMM_MAX_FRAMES;
    for (uint64_t f = f0; f < f1; f++) bmp_set(f);
}

static void pmm_mark_range_free(uint64_t start, uint64_t end) {
    if (end <= start) return;
    uint64_t a = (start + PAGE_SIZE - 1ULL) & PAGE_MASK;
    uint64_t b = end & PAGE_MASK;
    if (b <= a) return;
    if (b > PMM_MAX_PHYS) b = PMM_MAX_PHYS;
    uint64_t f0 = a / PAGE_SIZE;
    uint64_t f1 = b / PAGE_SIZE;
    for (uint64_t f = f0; f < f1; f++) {
        bmp_clear(f);
        g_pmm_total_ram++;
    }
    if (f1 > g_pmm_max_frame) g_pmm_max_frame = f1;
}

void pmm_init(const PhysMemRegion *regions, uint32_t count,
              uint64_t mb_phys, uint32_t mb_size) {
    memset(g_pmm_bmp, 0xFF, sizeof(g_pmm_bmp));
    g_pmm_max_frame  = 0;
    g_pmm_total_free = 0;
    g_pmm_total_ram  = 0;
    g_pmm_next_hint  = 256;

    uint64_t kstart = (uint64_t)(uintptr_t)_kernel_phys_start;
    uint64_t kend   = (uint64_t)(uintptr_t)_kernel_phys_end;
    int kernel_covered = 0;

    for (uint32_t i = 0; i < count; i++) {
        if (regions[i].type != 1u || regions[i].len == 0) continue;
        uint64_t rstart = regions[i].addr;
        uint64_t rend   = rstart + regions[i].len;
        if (rend < rstart) rend = PMM_MAX_PHYS; /* overflow guard */

        if (rstart <= kstart && kend <= rend) {
            kernel_covered = 1;
        }
        pmm_mark_range_free(rstart, rend);
    }

    if (!kernel_covered) {
        serial_printf("[PMM] FATAL: kernel physical [0x%llX..0x%llX) not inside usable Multiboot2 RAM!\n",
                      (unsigned long long)kstart, (unsigned long long)kend);
        for (;;) { cli(); hlt(); }
    }

    /* Reserve low 1 MiB (BIOS/IVT/EBDA/VGA), kernel image, and Multiboot2 info. */
    pmm_mark_range_used(0, 0x100000ULL);
    pmm_mark_range_used(kstart, kend);
    if (mb_phys && mb_size) {
        pmm_mark_range_used(mb_phys, mb_phys + (uint64_t)mb_size);
    }

    serial_printf("[PMM] Kernel phys [0x%llX..0x%llX) verified in usable RAM (%llu KB).\n",
                  (unsigned long long)kstart, (unsigned long long)kend,
                  (unsigned long long)((kend - kstart) / 1024ULL));
    serial_printf("[PMM] Frame allocator online: %llu / %llu frames free (~%llu MB available).\n",
                  (unsigned long long)g_pmm_total_free,
                  (unsigned long long)g_pmm_total_ram,
                  (unsigned long long)((g_pmm_total_free * PAGE_SIZE) / (1024ULL * 1024ULL)));
}

uint64_t pmm_alloc_frame(void) {
    uintptr_t flags = irq_save();
    if (g_pmm_total_free == 0 || g_pmm_max_frame <= 256) {
        irq_restore(flags);
        return 0;
    }

    uint64_t start = g_pmm_next_hint;
    if (start < 256 || start >= g_pmm_max_frame) start = 256;

    for (int pass = 0; pass < 2; pass++) {
        uint64_t lo = (pass == 0) ? start : 256;
        uint64_t hi = (pass == 0) ? g_pmm_max_frame : start;
        for (uint64_t f = lo; f < hi; f++) {
            if (!bmp_test(f)) {
                bmp_set(f);
                g_pmm_next_hint = f + 1;
                irq_restore(flags);
                return f * PAGE_SIZE;
            }
        }
    }

    irq_restore(flags);
    return 0;
}

void pmm_free_frame(uint64_t phys_addr) {
    if ((phys_addr & (PAGE_SIZE - 1ULL)) != 0) return;
    uint64_t frame = phys_addr / PAGE_SIZE;
    if (frame < 256 || frame >= g_pmm_max_frame) return;
    uintptr_t flags = irq_save();
    bmp_clear(frame);
    if (frame < g_pmm_next_hint) g_pmm_next_hint = frame;
    irq_restore(flags);
}

uint64_t pmm_free_frames(void)  { return g_pmm_total_free; }
uint64_t pmm_total_frames(void) { return g_pmm_total_ram; }

/* ---------------- 4-Level Paging (VMM) ---------------- */
static uint64_t g_pml4_phys = 0;

static uint64_t alloc_zero_table(void) {
    uint64_t pa = pmm_alloc_frame();
    if (!pa) {
        serial_printf("[VMM] FATAL: out of physical frames for page table!\n");
        for (;;) { cli(); hlt(); }
    }
    memset(phys_to_virt(pa), 0, PAGE_SIZE);
    return pa;
}

static inline void invlpg(uintptr_t addr) {
    __asm__ volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static uint64_t *vmm_get_pte(uintptr_t virt, int create) {
    uint64_t v = (uint64_t)virt;
    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;
    uint64_t idx1 = (v >> 12) & 0x1FFu;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(g_pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) {
        if (!create) return NULL;
        pml4[idx4] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }

    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (!(pdpt[idx3] & PTE_PRESENT)) {
        if (!create) return NULL;
        pdpt[idx3] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }
    if (pdpt[idx3] & PTE_PS) return NULL;

    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    if (!(pd[idx2] & PTE_PRESENT)) {
        if (!create) return NULL;
        pd[idx2] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }
    if (pd[idx2] & PTE_PS) return NULL;

    uint64_t *pt = (uint64_t *)phys_to_virt(pd[idx2] & PTE_ADDR_MASK);
    return &pt[idx1];
}

int vmm_map_page(uintptr_t virt, uint64_t phys, uint64_t flags) {
    uintptr_t irq = irq_save();
    uint64_t *pte = vmm_get_pte(virt, 1);
    if (!pte) {
        irq_restore(irq);
        return -1;
    }
    *pte = (phys & PTE_ADDR_MASK) | (flags & ~PTE_ADDR_MASK) | PTE_PRESENT;
    if (g_phys_map_offset != 0) invlpg(virt);
    irq_restore(irq);
    return 0;
}

void vmm_unmap_page(uintptr_t virt) {
    uintptr_t irq = irq_save();
    uint64_t *pte = vmm_get_pte(virt, 0);
    if (pte && (*pte & PTE_PRESENT)) {
        *pte = 0;
        if (g_phys_map_offset != 0) invlpg(virt);
    }
    irq_restore(irq);
}

uint64_t vmm_virt_to_phys(uintptr_t virt) {
    uint64_t *pte = vmm_get_pte(virt, 0);
    if (!pte || !(*pte & PTE_PRESENT)) return 0;
    return (*pte & PTE_ADDR_MASK) | ((uint64_t)virt & (PAGE_SIZE - 1ULL));
}

static void vmm_map_2m(uintptr_t virt, uint64_t phys, uint64_t flags) {
    uint64_t v = (uint64_t)virt;
    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(g_pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) {
        pml4[idx4] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (!(pdpt[idx3] & PTE_PRESENT)) {
        pdpt[idx3] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }
    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    pd[idx2] = (phys & ~0x1FFFFFULL) | flags | PTE_PS | PTE_PRESENT;
}

static int is_guard_page(uintptr_t va, const uintptr_t *guards, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (va == (guards[i] & PAGE_MASK)) return 1;
    }
    return 0;
}

/* ---------------- Paged Kernel Heap Backend ---------------- */
static size_t g_heap_mapped = 0;

void *vmm_heap_base(void) {
    return (void *)(uintptr_t)KHEAP_VIRT_BASE;
}

size_t vmm_heap_size(void) {
    return g_heap_mapped;
}

size_t vmm_heap_grow(size_t min_bytes) {
    if (min_bytes == 0) return 0;
    size_t pages = (min_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (pages < 16) pages = 16; /* grow in >= 64 KiB chunks */

    size_t add_bytes = pages * (size_t)PAGE_SIZE;
    if (g_heap_mapped >= KHEAP_MAX_SIZE || add_bytes > (size_t)(KHEAP_MAX_SIZE - g_heap_mapped)) {
        return 0;
    }

    size_t mapped_now = 0;
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) break;
        uintptr_t va = (uintptr_t)(KHEAP_VIRT_BASE + g_heap_mapped);
        if (vmm_map_page(va, pa, PTE_WRITABLE) != 0) {
            pmm_free_frame(pa);
            break;
        }
        g_heap_mapped += (size_t)PAGE_SIZE;
        mapped_now += (size_t)PAGE_SIZE;
    }
    return mapped_now;
}

/* ---------------- Guarded Thread Stack Allocator ---------------- */
#define KSTACK_SLOT_STRIDE (32ULL * 1024ULL) /* 4K guard + 16K stack + 12K buffer */
static void *g_slot_stacks[16];

void *vmm_alloc_thread_stack(int slot, size_t stack_bytes) {
    if (slot <= 0 || slot >= 16) return NULL;
    if (g_slot_stacks[slot]) return g_slot_stacks[slot];

    size_t pages = (stack_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if ((pages + 1) * PAGE_SIZE > KSTACK_SLOT_STRIDE) return NULL;

    uintptr_t slot_base  = (uintptr_t)(KSTACK_VIRT_BASE + (uint64_t)slot * KSTACK_SLOT_STRIDE);
    uintptr_t guard_va   = slot_base;             /* intentionally left unmapped */
    uintptr_t stack_base = slot_base + PAGE_SIZE; /* mapped stack starts above guard */

    vmm_unmap_page(guard_va);
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) return NULL;
        if (vmm_map_page(stack_base + i * PAGE_SIZE, pa, PTE_WRITABLE) != 0) {
            pmm_free_frame(pa);
            return NULL;
        }
        memset((void *)(stack_base + i * PAGE_SIZE), 0, PAGE_SIZE);
    }

    g_slot_stacks[slot] = (void *)stack_base;
    serial_printf("[VMM] Thread slot %d stack @ %p..%p (guard page unmapped @ %p)\n",
                  slot, (void *)stack_base, (void *)(stack_base + pages * PAGE_SIZE),
                  (void *)guard_va);
    return (void *)stack_base;
}

void vmm_init(uint64_t lfb_phys, uint64_t lfb_size,
              const uintptr_t *guard_pages, size_t guard_count,
              uintptr_t *out_lfb_virt) {
    g_phys_map_offset = 0; /* identity map from boot.S is active */
    g_pml4_phys = alloc_zero_table();

    /* 1. Direct Physical Map (HHDM) at 0xFFFF880000000000 covering 0..4 GiB (2 MiB pages). */
    for (uint64_t pa = 0; pa < PMM_MAX_PHYS; pa += 0x200000ULL) {
        vmm_map_2m((uintptr_t)(HHDM_VIRT_BASE + pa), pa, PTE_WRITABLE);
    }

    /* 2. Higher-Half Kernel Image mapped at 4 KiB granularity with guard pages unmapped. */
    uintptr_t kva_start = (uintptr_t)_kernel_vma_start & PAGE_MASK;
    uintptr_t kva_end   = ((uintptr_t)_kernel_vma_end + PAGE_SIZE - 1ULL) & PAGE_MASK;
    uintptr_t txt_start = (uintptr_t)_text_start;
    uintptr_t txt_end   = (uintptr_t)_text_end;
    uintptr_t ro_start  = (uintptr_t)_rodata_start;
    uintptr_t ro_end    = (uintptr_t)_rodata_end;

    size_t unmapped_guards = 0;
    for (uintptr_t va = kva_start; va < kva_end; va += PAGE_SIZE) {
        if (is_guard_page(va, guard_pages, guard_count)) {
            unmapped_guards++;
            continue; /* leave guard page unmapped */
        }
        uint64_t pa = (uint64_t)va - KERNEL_VMA_BASE;
        uint64_t flags = PTE_WRITABLE;
        if ((va >= txt_start && va < txt_end) || (va >= ro_start && va < ro_end)) {
            flags = 0; /* read-only .text / .rodata */
        }
        vmm_map_page(va, pa, flags);
    }

    /* 3. Linear Framebuffer MMIO mapping at LFB_VIRT_BASE (uncacheable/WT). */
    uintptr_t lfb_virt = 0;
    if (lfb_phys != 0 && lfb_size > 0) {
        uint64_t base_aligned = lfb_phys & PAGE_MASK;
        uint64_t off          = lfb_phys & (PAGE_SIZE - 1ULL);
        uint64_t map_bytes    = (off + lfb_size + PAGE_SIZE - 1ULL) & PAGE_MASK;
        for (uint64_t pos = 0; pos < map_bytes; pos += PAGE_SIZE) {
            vmm_map_page((uintptr_t)(LFB_VIRT_BASE + pos),
                         base_aligned + pos,
                         PTE_WRITABLE | PTE_PWT | PTE_PCD);
        }
        lfb_virt = (uintptr_t)(LFB_VIRT_BASE + off);
    }

    /* 4. Pre-map initial 4 MiB paged kernel heap at KHEAP_VIRT_BASE.
     *    Note: KHEAP_VIRT_BASE - PAGE_SIZE is intentionally unmapped. */
    g_heap_mapped = 0;
    size_t init_heap = vmm_heap_grow(4u * 1024u * 1024u);

    /* 5. Activate our 4-level page table (PML4[0] is now UNMAPPED!). */
    __asm__ volatile("movq %0, %%cr3" : : "r"(g_pml4_phys) : "memory");
    g_phys_map_offset = HHDM_VIRT_BASE;

    if (out_lfb_virt) *out_lfb_virt = lfb_virt;

    serial_printf("[VMM] 4-level paging active (CR3=0x%llX, PML4[0] unmapped, %llu guard pages unmapped).\n",
                  (unsigned long long)g_pml4_phys, (unsigned long long)unmapped_guards);
    serial_printf("[VMM] HHDM=%p LFB=%p KHEAP=%p (%u KB mapped).\n",
                  (void *)(uintptr_t)HHDM_VIRT_BASE,
                  (void *)lfb_virt,
                  (void *)(uintptr_t)KHEAP_VIRT_BASE,
                  (unsigned)(init_heap / 1024u));
}
