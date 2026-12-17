#include "mm.h"
#include "io.h"
#include "spinlock.h"
#include "percpu.h"
#include "apic.h"
#include "smp.h"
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
extern uint64_t g_kernel_phys_delta;

static inline uint64_t kernel_va_to_pa(uintptr_t va) {
    return ((uint64_t)va - KERNEL_VMA_BASE) + g_kernel_phys_delta;
}

/* ---------------- Physical Frame Allocator (PMM) ----------------
 * Dynamic bitmap placed in usable RAM below 4 GiB, supporting up to 64 GiB
 * physical RAM (1 bit per 4 KiB frame; bit = 1 -> reserved/allocated, 0 -> free). */
#define PMM_MAX_SUPPORTED_PHYS (64ULL * 1024ULL * 1024ULL * 1024ULL)
#define PMM_BOOT_IDENT_LIMIT   (4ULL * 1024ULL * 1024ULL * 1024ULL)

static uint64_t g_pmm_bmp_phys    = 0;
static uint64_t g_pmm_bmp_bytes   = 0;
static uint64_t g_pmm_max_phys    = 0;
static uint64_t g_pmm_max_frame   = 0;
static uint64_t g_pmm_total_free  = 0;
static uint64_t g_pmm_total_ram   = 0;
static uint64_t g_pmm_next_hint   = 256; /* start searching at 1 MiB */
static uint64_t g_ap_trampoline_phys = 0;

/* Offset from physical address to kernel-accessible virtual address:
 * 0 before CR3 switches (boot identity map), HHDM_VIRT_BASE after. */
static uint64_t g_phys_map_offset = 0;

static inline void *phys_to_virt(uint64_t phys) {
    return (void *)(uintptr_t)(phys + g_phys_map_offset);
}

static inline uint8_t *pmm_bmp(void) {
    return (uint8_t *)phys_to_virt(g_pmm_bmp_phys);
}

static inline int bmp_test(uint64_t frame) {
    return (pmm_bmp()[frame >> 3] >> (frame & 7u)) & 1;
}

static inline void bmp_set(uint64_t frame) {
    if (frame >= g_pmm_max_frame) return;
    uint8_t *bmp = pmm_bmp();
    uint8_t mask = (uint8_t)(1u << (frame & 7u));
    if (!(bmp[frame >> 3] & mask)) {
        bmp[frame >> 3] |= mask;
        if (g_pmm_total_free > 0) g_pmm_total_free--;
    }
}

static inline void bmp_clear(uint64_t frame) {
    if (frame >= g_pmm_max_frame) return;
    uint8_t *bmp = pmm_bmp();
    uint8_t mask = (uint8_t)(1u << (frame & 7u));
    if (bmp[frame >> 3] & mask) {
        bmp[frame >> 3] &= (uint8_t)~mask;
        g_pmm_total_free++;
    }
}

static void pmm_mark_range_used(uint64_t start, uint64_t end) {
    if (end <= start || g_pmm_max_frame == 0) return;
    if (start >= g_pmm_max_phys) return;
    uint64_t clamped_end = (end > g_pmm_max_phys) ? g_pmm_max_phys : end;
    uint64_t f0 = start / PAGE_SIZE;
    uint64_t f1 = (clamped_end + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (f1 > g_pmm_max_frame) f1 = g_pmm_max_frame;
    for (uint64_t f = f0; f < f1; f++) bmp_set(f);
}

static void pmm_mark_range_free(uint64_t start, uint64_t end) {
    if (end <= start || g_pmm_max_frame == 0) return;
    if (start > g_pmm_max_phys - PAGE_SIZE) return;
    uint64_t a = (start + PAGE_SIZE - 1ULL) & PAGE_MASK;
    uint64_t b = (end > g_pmm_max_phys) ? g_pmm_max_phys : (end & PAGE_MASK);
    if (b <= a) return;
    uint64_t f0 = a / PAGE_SIZE;
    uint64_t f1 = b / PAGE_SIZE;
    if (f1 > g_pmm_max_frame) f1 = g_pmm_max_frame;

    uint8_t *bmp = pmm_bmp();
    uint64_t f = f0;
    while (f < f1 && (f & 7u) != 0) {
        if (bmp_test(f)) {
            bmp_clear(f);
            g_pmm_total_ram++;
        }
        f++;
    }
    while (f + 8ULL <= f1) {
        uint64_t bi = f >> 3;
        if (bmp[bi] == 0xFFu) {
            bmp[bi] = 0x00u;
            g_pmm_total_free += 8ULL;
            g_pmm_total_ram  += 8ULL;
        } else {
            for (uint64_t k = 0; k < 8ULL; k++) {
                if (bmp_test(f + k)) {
                    bmp_clear(f + k);
                    g_pmm_total_ram++;
                }
            }
        }
        f += 8ULL;
    }
    while (f < f1) {
        if (bmp_test(f)) {
            bmp_clear(f);
            g_pmm_total_ram++;
        }
        f++;
    }
}

typedef struct {
    uint64_t start;
    uint64_t end;
} PhysSpan;

static PhysSpan g_pmm_usable[MM_MAX_REGIONS];
static uint32_t g_pmm_usable_count = 0;

static uint64_t pmm_find_bitmap_slot(uint64_t needed_bytes, uint32_t n_merged,
                                     uint64_t kstart, uint64_t kend,
                                     uint64_t mb_start, uint64_t mb_end,
                                     const PhysMemRegion *regions, uint32_t count) {
    for (uint32_t i = 0; i < n_merged; i++) {
        uint64_t lo = g_pmm_usable[i].start;
        uint64_t hi = g_pmm_usable[i].end;
        if (lo < 0x100000ULL) lo = 0x100000ULL;
        if (hi > PMM_BOOT_IDENT_LIMIT) hi = PMM_BOOT_IDENT_LIMIT;
        lo = (lo + PAGE_SIZE - 1ULL) & PAGE_MASK;
        hi = hi & PAGE_MASK;
        if (hi <= lo || hi - lo < needed_bytes) continue;

        uint64_t cand = lo;
        while (cand <= hi - needed_bytes) {
            uint64_t cand_end = cand + needed_bytes;
            uint64_t jump_to = 0;

            if (cand < kend && cand_end > kstart) {
                jump_to = kend;
            } else if (mb_end > mb_start && cand < mb_end && cand_end > mb_start) {
                jump_to = mb_end;
            } else {
                for (uint32_t r = 0; r < count; r++) {
                    if (regions[r].type == 1u || regions[r].len == 0) continue;
                    uint64_t rs = regions[r].addr;
                    uint64_t re = rs + regions[r].len;
                    if (re < rs) re = ~0ULL;
                    if (cand < re && cand_end > rs) {
                        jump_to = re;
                        break;
                    }
                }
            }

            if (jump_to == 0) return cand;
            uint64_t next = (jump_to + PAGE_SIZE - 1ULL) & PAGE_MASK;
            if (next <= cand || next > hi) break;
            cand = next;
        }
    }
    return 0;
}

static const char *mb2_type_name(uint32_t type) {
    switch (type) {
    case 1u: return "AVAILABLE";
    case 2u: return "RESERVED";
    case 3u: return "ACPI_RECLAIMABLE";
    case 4u: return "ACPI_NVS";
    case 5u: return "BAD_RAM";
    default: return "OTHER";
    }
}

/* Saved Multiboot2 regions copied during pmm_init() so vmm_init() maps
 * strictly RAM (usable + ACPI reclaimable + ACPI NVS) into the HHDM. */
static PhysMemRegion g_mm_regions[MM_MAX_REGIONS];
static uint32_t      g_mm_region_count = 0;

void pmm_init(const PhysMemRegion *regions, uint32_t count,
              uint64_t mb_phys, uint32_t mb_size) {
    g_pmm_bmp_phys   = 0;
    g_pmm_bmp_bytes  = 0;
    g_pmm_max_phys   = 0;
    g_pmm_max_frame  = 0;
    g_pmm_total_free = 0;
    g_pmm_total_ram  = 0;
    g_pmm_next_hint  = 256;
    g_ap_trampoline_phys = 0;

    g_mm_region_count = (count > MM_MAX_REGIONS) ? MM_MAX_REGIONS : count;
    for (uint32_t i = 0; i < g_mm_region_count; i++) {
        g_mm_regions[i] = regions[i];
    }

    uint64_t kstart = (uint64_t)(uintptr_t)_kernel_phys_start + g_kernel_phys_delta;
    uint64_t kend   = (uint64_t)(uintptr_t)_kernel_phys_end   + g_kernel_phys_delta;
    uint64_t mb_end = (mb_phys && mb_size) ? (mb_phys + (uint64_t)mb_size) : 0;

    /* Collect all usable (type == 1) Multiboot2 memory regions. */
    uint32_t n_usable = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (regions[i].type != 1u || regions[i].len == 0) continue;
        if (n_usable >= MM_MAX_REGIONS) break;
        uint64_t rstart = regions[i].addr;
        uint64_t rend   = rstart + regions[i].len;
        if (rend < rstart) rend = ~0ULL; /* overflow guard */
        g_pmm_usable[n_usable].start = rstart;
        g_pmm_usable[n_usable].end   = rend;
        n_usable++;
    }

    /* Sort usable spans by start address (insertion sort). */
    for (uint32_t i = 1; i < n_usable; i++) {
        PhysSpan cur = g_pmm_usable[i];
        uint32_t j = i;
        while (j > 0 && g_pmm_usable[j - 1].start > cur.start) {
            g_pmm_usable[j] = g_pmm_usable[j - 1];
            j--;
        }
        g_pmm_usable[j] = cur;
    }

    /* Merge adjacent or overlapping usable regions (common under UEFI/OVMF). */
    uint32_t n_merged = 0;
    for (uint32_t i = 0; i < n_usable; i++) {
        if (n_merged > 0 && g_pmm_usable[i].start <= g_pmm_usable[n_merged - 1].end) {
            if (g_pmm_usable[i].end > g_pmm_usable[n_merged - 1].end) {
                g_pmm_usable[n_merged - 1].end = g_pmm_usable[i].end;
            }
        } else {
            g_pmm_usable[n_merged++] = g_pmm_usable[i];
        }
    }
    g_pmm_usable_count = n_merged;

    /* Validate kernel coverage and find top of physical usable RAM (up to 64 GiB). */
    int kernel_covered = 0;
    uint64_t max_usable = 0;
    for (uint32_t i = 0; i < n_merged; i++) {
        uint64_t mstart = g_pmm_usable[i].start;
        uint64_t mend   = g_pmm_usable[i].end;
        if (mstart <= kstart && kend <= mend) {
            kernel_covered = 1;
        }
        uint64_t clamped = (mend > PMM_MAX_SUPPORTED_PHYS) ? PMM_MAX_SUPPORTED_PHYS : mend;
        if (clamped > max_usable) max_usable = clamped;
    }

    /* Check for explicit non-usable Multiboot2 region conflicts with kernel range. */
    int kernel_conflict = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (regions[i].type == 1u || regions[i].len == 0) continue;
        uint64_t rstart = regions[i].addr;
        uint64_t rend   = rstart + regions[i].len;
        if (rend < rstart) rend = ~0ULL;
        if (rstart < kend && rend > kstart) {
            kernel_conflict = 1;
        }
    }

    if (!kernel_covered || kernel_conflict) {
        serial_printf("[PMM] FATAL: kernel physical [0x%llX..0x%llX) not safely inside usable Multiboot2 RAM (covered=%d conflict=%d)!\n",
                      (unsigned long long)kstart, (unsigned long long)kend,
                      kernel_covered, kernel_conflict);
        for (uint32_t i = 0; i < count; i++) {
            uint64_t rstart = regions[i].addr;
            uint64_t rend   = rstart + regions[i].len;
            if (rend < rstart) rend = ~0ULL;
            if (rstart < kend && rend > kstart) {
                serial_printf("[PMM]   overlapping mmap[%u]: [0x%llX..0x%llX) len=0x%llX type=%u (%s)\n",
                              i, (unsigned long long)rstart, (unsigned long long)rend,
                              (unsigned long long)regions[i].len, regions[i].type,
                              mb2_type_name(regions[i].type));
            }
        }
        for (uint32_t i = 0; i < n_merged; i++) {
            serial_printf("[PMM]   merged usable[%u]: [0x%llX..0x%llX)\n",
                          i, (unsigned long long)g_pmm_usable[i].start,
                          (unsigned long long)g_pmm_usable[i].end);
        }
        serial_printf("System halted.\n");
        for (;;) { cli(); hlt(); }
    }

    g_pmm_max_phys  = max_usable & PAGE_MASK;
    g_pmm_max_frame = g_pmm_max_phys / PAGE_SIZE;
    uint64_t raw_bmp_bytes = (g_pmm_max_frame + 7ULL) / 8ULL;
    g_pmm_bmp_bytes = (raw_bmp_bytes + PAGE_SIZE - 1ULL) & PAGE_MASK;

    g_pmm_bmp_phys = pmm_find_bitmap_slot(g_pmm_bmp_bytes, n_merged,
                                          kstart, kend, mb_phys, mb_end,
                                          regions, count);
    if (!g_pmm_bmp_phys) {
        serial_printf("[PMM] FATAL: cannot place %llu KB PMM bitmap in usable RAM below 4 GiB!\n",
                      (unsigned long long)(g_pmm_bmp_bytes / 1024ULL));
        serial_printf("System halted.\n");
        for (;;) { cli(); hlt(); }
    }

    /* Mark entire bitmap reserved, then free merged usable spans. */
    memset(pmm_bmp(), 0xFF, (size_t)g_pmm_bmp_bytes);
    for (uint32_t i = 0; i < n_merged; i++) {
        pmm_mark_range_free(g_pmm_usable[i].start, g_pmm_usable[i].end);
    }

    /* Re-reserve all non-usable Multiboot2 regions. */
    for (uint32_t i = 0; i < count; i++) {
        if (regions[i].type == 1u || regions[i].len == 0) continue;
        uint64_t rstart = regions[i].addr;
        uint64_t rend   = rstart + regions[i].len;
        if (rend < rstart) rend = ~0ULL;
        pmm_mark_range_used(rstart, rend);
    }

    /* Reserve kernel image, Multiboot2 info, and PMM bitmap first. */
    pmm_mark_range_used(kstart, kend);
    if (mb_phys && mb_size) {
        pmm_mark_range_used(mb_phys, mb_end);
    }
    pmm_mark_range_used(g_pmm_bmp_phys, g_pmm_bmp_phys + g_pmm_bmp_bytes);

    /* Reserve one verified usable 4 KiB page below 1 MiB (avoiding page 0 IVT/BDA
     * and EBDA >= 0x9F000) for the real-mode AP SIPI trampoline, BEFORE marking
     * all of [0, 1 MiB) permanently used so PMM never hands it out again. */
    uint64_t tramp_max_f = (g_pmm_max_frame < 0x9Fu) ? g_pmm_max_frame : 0x9Fu;
    for (uint64_t f = 8u; f < tramp_max_f; f++) {
        if (!bmp_test(f)) {
            g_ap_trampoline_phys = f * PAGE_SIZE;
            break;
        }
    }
    if (g_ap_trampoline_phys == 0ULL) {
        uint64_t lo_max = (g_pmm_max_frame < 8u) ? g_pmm_max_frame : 8u;
        for (uint64_t f = 1u; f < lo_max; f++) {
            if (!bmp_test(f)) {
                g_ap_trampoline_phys = f * PAGE_SIZE;
                break;
            }
        }
    }

    /* Reserve all of low 1 MiB (BIOS/IVT/EBDA/VGA + permanently reserved AP trampoline). */
    pmm_mark_range_used(0, 0x100000ULL);

    if (n_usable != n_merged) {
        serial_printf("[PMM] Merged %u usable Multiboot2 regions into %u contiguous range(s).\n",
                      n_usable, n_merged);
    }
    serial_printf("[PMM] Kernel phys [0x%llX..0x%llX) verified in usable RAM (%llu KB).\n",
                  (unsigned long long)kstart, (unsigned long long)kend,
                  (unsigned long long)((kend - kstart) / 1024ULL));
    serial_printf("[PMM] Dynamic bitmap @ phys 0x%llX (%llu KB, max_phys=0x%llX).\n",
                  (unsigned long long)g_pmm_bmp_phys,
                  (unsigned long long)(g_pmm_bmp_bytes / 1024ULL),
                  (unsigned long long)g_pmm_max_phys);
    serial_printf("[PMM] Frame allocator online: %llu / %llu frames free (~%llu MB available).\n",
                  (unsigned long long)g_pmm_total_free,
                  (unsigned long long)g_pmm_total_ram,
                  (unsigned long long)((g_pmm_total_free * PAGE_SIZE) / (1024ULL * 1024ULL)));
    if (g_ap_trampoline_phys != 0ULL) {
        serial_printf("[PMM] Reserved AP trampoline page @ phys 0x%llX (SIPI vector 0x%02X).\n",
                      (unsigned long long)g_ap_trampoline_phys,
                      (unsigned)(g_ap_trampoline_phys >> 12));
    } else {
        serial_printf("[WARN] PMM: no usable RAM page below 1 MiB for AP trampoline.\n");
    }
}

static SpinLock        g_pmm_lock          = SPINLOCK_INIT_RANK(LOCK_RANK_PMM, "pmm");

/* S0.4: Permanent frame quarantine list for frames whose TLB shootdown failed.
 * Metadata is stored out-of-band (never inside quarantined frames themselves)
 * while the PMM bitmap bits remain permanently set so quarantined frames can
 * never be reallocated. */
#define PMM_QUARANTINE_CHUNK_CAP 510u
typedef struct PmmQuarantineChunk {
    uint64_t                   frames[PMM_QUARANTINE_CHUNK_CAP];
    uint32_t                   count;
    uint32_t                   pad;
    struct PmmQuarantineChunk *next;
} PmmQuarantineChunk;
_Static_assert(sizeof(PmmQuarantineChunk) == PAGE_SIZE, "PmmQuarantineChunk must be 4096 bytes");

static PmmQuarantineChunk  g_pmm_quarantine_head;
static PmmQuarantineChunk *g_pmm_quarantine_tail  = &g_pmm_quarantine_head;
static uint64_t            g_pmm_quarantine_count = 0ULL;

uint64_t pmm_ap_trampoline_phys(void) { return g_ap_trampoline_phys; }

static uint64_t pmm_alloc_frame_range_locked(uint64_t min_phys, uint64_t max_phys) {
    if (g_pmm_total_free == 0 || g_pmm_max_frame <= 256 || !g_pmm_bmp_phys) {
        return 0;
    }

    uint64_t fmin = (min_phys + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (fmin < 256) fmin = 256;
    uint64_t fmax = (max_phys == ~0ULL || max_phys > g_pmm_max_phys)
                    ? g_pmm_max_frame
                    : (max_phys / PAGE_SIZE);
    if (fmax > g_pmm_max_frame) fmax = g_pmm_max_frame;
    if (fmin >= fmax) {
        return 0;
    }

    uint64_t start = (g_pmm_next_hint >= fmin && g_pmm_next_hint < fmax)
                     ? g_pmm_next_hint : fmin;
    uint8_t *bmp = pmm_bmp();

    for (int pass = 0; pass < 2; pass++) {
        uint64_t lo = (pass == 0) ? start : fmin;
        uint64_t hi = (pass == 0) ? fmax  : start;
        uint64_t f = lo;
        while (f < hi) {
            if ((f & 7u) == 0 && f + 8ULL <= hi && bmp[f >> 3] == 0xFFu) {
                f += 8ULL;
                continue;
            }
            if (!bmp_test(f)) {
                bmp_set(f);
                if (fmin == 256 && fmax == g_pmm_max_frame) {
                    g_pmm_next_hint = f + 1;
                }
                return f * PAGE_SIZE;
            }
            f++;
        }
    }
    return 0;
}

static int pmm_is_frame_quarantined_locked(uint64_t phys_addr) {
    for (const PmmQuarantineChunk *c = &g_pmm_quarantine_head; c != NULL; c = c->next) {
        for (uint32_t i = 0; i < c->count; i++) {
            if (c->frames[i] == phys_addr) return 1;
        }
    }
    return 0;
}

uint64_t pmm_alloc_frame_range(uint64_t min_phys, uint64_t max_phys) {
    uintptr_t flags = spin_lock_irqsave(&g_pmm_lock);
    uint64_t pa = pmm_alloc_frame_range_locked(min_phys, max_phys);
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return pa;
}

uint64_t pmm_alloc_frame(void) {
    return pmm_alloc_frame_range(0x100000ULL, ~0ULL);
}

void pmm_quarantine_frame(uint64_t phys_addr) {
    if ((phys_addr & (PAGE_SIZE - 1ULL)) != 0) return;
    uint64_t frame = phys_addr / PAGE_SIZE;
    if (frame < 256 || frame >= g_pmm_max_frame || !g_pmm_bmp_phys) return;

    uintptr_t flags = spin_lock_irqsave(&g_pmm_lock);
    if (pmm_is_frame_quarantined_locked(phys_addr)) {
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        return;
    }
    /* Keep the PMM bitmap bit permanently allocated so this frame is never reused. */
    bmp_set(frame);
    if (g_pmm_quarantine_tail->count >= PMM_QUARANTINE_CHUNK_CAP && g_phys_map_offset != 0) {
        uint64_t chunk_pa = pmm_alloc_frame_range_locked(0x100000ULL, ~0ULL);
        if (chunk_pa != 0ULL) {
            PmmQuarantineChunk *nc = (PmmQuarantineChunk *)phys_to_virt(chunk_pa);
            memset(nc, 0, sizeof(*nc));
            g_pmm_quarantine_tail->next = nc;
            g_pmm_quarantine_tail = nc;
        }
    }
    if (g_pmm_quarantine_tail->count < PMM_QUARANTINE_CHUNK_CAP) {
        g_pmm_quarantine_tail->frames[g_pmm_quarantine_tail->count++] = phys_addr;
    }
    atomic_fetch_add_acq_rel(&g_pmm_quarantine_count, 1ULL);
    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

uint64_t pmm_quarantined_frames(void) {
    return atomic_load_acquire(&g_pmm_quarantine_count);
}

int pmm_is_frame_quarantined(uint64_t phys_addr) {
    if (atomic_load_acquire(&g_pmm_quarantine_count) == 0ULL) return 0;
    uintptr_t flags = spin_lock_irqsave(&g_pmm_lock);
    int found = pmm_is_frame_quarantined_locked(phys_addr);
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return found;
}

void pmm_free_frame(uint64_t phys_addr) {
    if ((phys_addr & (PAGE_SIZE - 1ULL)) != 0) return;
    uint64_t frame = phys_addr / PAGE_SIZE;
    if (frame < 256 || frame >= g_pmm_max_frame || !g_pmm_bmp_phys) return;
    uintptr_t flags = spin_lock_irqsave(&g_pmm_lock);
    if (__builtin_expect(atomic_load_relaxed(&g_pmm_quarantine_count) != 0ULL, 0) &&
        pmm_is_frame_quarantined_locked(phys_addr)) {
        spin_unlock_irqrestore(&g_pmm_lock, flags);
        return;
    }
    bmp_clear(frame);
    if (frame < g_pmm_next_hint) g_pmm_next_hint = frame;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
}

uint64_t pmm_free_frames(void) {
    uintptr_t flags = spin_lock_irqsave(&g_pmm_lock);
    uint64_t v = g_pmm_total_free;
    spin_unlock_irqrestore(&g_pmm_lock, flags);
    return v;
}
uint64_t pmm_total_frames(void) { return g_pmm_total_ram; }
uint64_t pmm_max_phys(void)     { return g_pmm_max_phys; }

/* ---------------- 4-Level Paging (VMM) with NX, W^X & PAT/MMIO ---------------- */
#define MMIO_TOTAL_PAGES (MMIO_VIRT_SIZE / PAGE_SIZE)

static uint64_t        g_pml4_phys = 0;
static VmmAddressSpace g_kernel_as = { 0, 1, 0, 0, SPINLOCK_INIT_RANK(LOCK_RANK_VMM_AS, "kernel_as") };
static SpinLock        g_vmm_kernel_lock = SPINLOCK_INIT_RANK(LOCK_RANK_VMM_KERNEL, "vmm_kernel");
static SpinLock        g_budget_lock     = SPINLOCK_INIT_RANK(LOCK_RANK_BUDGET, "user_budget");
static uint64_t        g_hhdm_mapped_size  = 0; /* highest mapped HHDM physical end */
static uint64_t        g_hhdm_mapped_bytes = 0; /* total RAM bytes mapped in HHDM */
static PhysSpan        g_hhdm_spans[MM_MAX_REGIONS * 2];
static uint32_t        g_hhdm_span_count   = 0;
static uint8_t         g_mmio_bmp[MMIO_TOTAL_PAGES / 8u];
#define MMIO_MAX_ALLOCS 256u
typedef struct {
    uint64_t orig_va;
    size_t   orig_size;
    uint64_t base_page;
    uint64_t pages;
    uint8_t  in_use;
} MmioAlloc;
static MmioAlloc       g_mmio_allocs[MMIO_MAX_ALLOCS];
static SpinLock        g_mmio_lock         = SPINLOCK_INIT_RANK(LOCK_RANK_MMIO, "mmio");

/* ---------------- Cross-CPU TLB Shootdown (Vector 0xF1) ---------------- */
#define TLB_SHOOTDOWN_TIMEOUT_US  2000000ULL /* 2 seconds calibrated */
#define TLB_SHOOTDOWN_MAX_RETRIES 3u

typedef struct {
    uint64_t         req_seq;
    uint64_t         ack_seq;
    uint64_t         pml4_phys; /* 0 = kernel-half flush; non-zero = user AS */
    VmmAddressSpace *as_ptr;    /* non-NULL for user AS (lazy active_cpus clear) */
    uintptr_t        start_va;
    size_t           pages;     /* 0 = full flush */
    int              is_global;
    int              pad;
} __attribute__((aligned(64))) TlbMailbox;

static TlbMailbox g_tlb_mailboxes[SMP_MAX_CPUS];
static SpinLock   g_tlb_lock            = SPINLOCK_INIT_RANK(LOCK_RANK_TLB, "tlb_shootdown");
static uint64_t   g_tlb_seq             = 0;
static uint64_t   g_tlb_shootdowns      = 0;
static uint64_t   g_tlb_ack_timeouts    = 0;
static uint64_t   g_tlb_lock_timeouts   = 0;
static uint64_t   g_tlb_ipi_retries     = 0;
static int        g_tlb_ready           = 0;
#ifdef DIMON_SELFTEST
/* S0.4 fault-injection hook (selftest only; never compiled into release ELF):
 * 0 = disabled (real timeouts panic as before)
 * 1 = inject unacked target to exercise IPI retries + ack timeout + quarantine
 * 2 = inject g_tlb_lock contention timeout to exercise retries + quarantine */
static int        g_tlb_selftest_inject = 0;

void vmm_tlb_selftest_set_inject(int mode) {
    atomic_store_release(&g_tlb_selftest_inject, mode);
}
#endif

static inline void invlpg_raw(uintptr_t addr) {
    __asm__ volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static void tlb_flush_local_range(uintptr_t start_va, size_t pages, int is_global) {
    if (pages > 0 && pages <= TLB_SHOOTDOWN_FULL_THRESHOLD) {
        /* invlpg invalidates both global and non-global leaf entries on x86_64. */
        uintptr_t base = start_va & PAGE_MASK;
        for (size_t i = 0; i < pages; i++) {
            invlpg_raw(base + i * PAGE_SIZE);
        }
        return;
    }
    if (is_global) {
        /* Global pages require CR4.PGE toggle (never rely solely on CR3 reload). */
        uint64_t cr4 = 0;
        __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
        if (cr4 & (1ULL << 7)) {
            __asm__ volatile("movq %0, %%cr4" : : "r"(cr4 & ~(1ULL << 7)) : "memory");
            __asm__ volatile("movq %0, %%cr4" : : "r"(cr4) : "memory");
            return;
        }
    }
    /* Non-global full flush (CR4.PCIDE is guaranteed 0 in Milestone 1E-3). */
    uint64_t cr3 = 0;
    __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("movq %0, %%cr3" : : "r"(cr3) : "memory");
}

void vmm_tlb_init(void) {
    memset(g_tlb_mailboxes, 0, sizeof(g_tlb_mailboxes));
    g_tlb_seq = 0ULL;
    atomic_store_release(&g_tlb_ready, 1);
}

uint64_t vmm_tlb_shootdown_count(void) {
    return atomic_load_acquire(&g_tlb_shootdowns);
}

uint64_t vmm_tlb_ack_timeout_count(void) {
    return atomic_load_acquire(&g_tlb_ack_timeouts);
}

uint64_t vmm_tlb_lock_timeout_count(void) {
    return atomic_load_acquire(&g_tlb_lock_timeouts);
}

uint64_t vmm_tlb_ipi_retry_count(void) {
    return atomic_load_acquire(&g_tlb_ipi_retries);
}

/* Lock-free local shootdown poll: called from ipi_tlb_c_handler() AND inside
 * spin-wait loops (vmm_tlb_shootdown / spin_lock_irqsave) to eliminate AB-BA
 * deadlock when two CPUs issue concurrent shootdowns with IF=0. */
void vmm_tlb_poll_local(void) {
    if (!atomic_load_acquire(&g_tlb_ready)) return;
    uintptr_t fl = irq_save();
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu || cpu->cpu_index >= SMP_MAX_CPUS) {
        irq_restore(fl);
        return;
    }
    TlbMailbox *mb = &g_tlb_mailboxes[cpu->cpu_index];

    uint64_t req = atomic_load_acquire(&mb->req_seq);
    uint64_t ack = atomic_load_relaxed(&mb->ack_seq);
    if (req == ack) {
        irq_restore(fl);
        return;
    }

    uint64_t         pml4_phys = atomic_load_relaxed(&mb->pml4_phys);
    VmmAddressSpace *as_ptr    = atomic_load_relaxed(&mb->as_ptr);
    uintptr_t        start_va  = atomic_load_relaxed(&mb->start_va);
    size_t           pages     = atomic_load_relaxed(&mb->pages);
    int              is_global = atomic_load_relaxed(&mb->is_global);

    if (atomic_load_acquire(&mb->req_seq) != req) {
        /* Mailbox was upgraded after an earlier timeout mid-read: flush globally. */
        tlb_flush_local_range(0, 0, 1);
        atomic_store_release(&mb->ack_seq, req);
        irq_restore(fl);
        return;
    }

    if (pml4_phys == 0ULL) {
        tlb_flush_local_range(start_va, pages, is_global);
    } else if (vmm_current_cr3() == pml4_phys) {
        tlb_flush_local_range(start_va, pages, is_global);
    } else if (as_ptr != NULL) {
        /* Lazy active_cpus cleanup: this CPU is no longer executing as_ptr. */
        atomic_and_acq_rel(&as_ptr->active_cpus, ~(1ULL << cpu->cpu_index));
    }

    atomic_store_release(&mb->ack_seq, req);
    irq_restore(fl);
}

int vmm_tlb_shootdown(VmmAddressSpace *as, uintptr_t start_va, size_t pages, int is_global) {
    if (g_phys_map_offset == 0) return 0;

    int is_kern = (!as || as->is_kernel);
    atomic_fetch_add_relaxed(&g_tlb_shootdowns, 1ULL);

    if (!atomic_load_acquire(&g_tlb_ready) || !apic_is_active() || cpu_count_online() <= 1u) {
        if (is_kern || vmm_current_cr3() == as->pml4_phys) {
            tlb_flush_local_range(start_va, pages, is_global);
        }
        return 0;
    }

    uint64_t timeout_us = TLB_SHOOTDOWN_TIMEOUT_US;
#ifdef DIMON_SELFTEST
    int inject_mode = atomic_load_acquire(&g_tlb_selftest_inject);
    if (inject_mode != 0) {
        timeout_us = 500ULL; /* 500 us window for deterministic selftest verification */
    }
#endif

    /* Acquire g_tlb_lock via deadlock-free trylock + poll loop so concurrent
     * shootdowns from two CPUs with IF=0 keep servicing each other's mailboxes.
     * S0.4: Retry up to TLB_SHOOTDOWN_MAX_RETRIES windows; if acquisition still
     * fails in release (or injected selftest), return -1 so caller quarantines
     * frames instead of freeing them to the PMM. */
    uintptr_t fl = 0;
    uint64_t lock_t0 = apic_time_stamp();
    uint32_t lock_spins = 0u;
    uint32_t lock_retries = 0u;
    for (;;) {
#ifdef DIMON_SELFTEST
        if (inject_mode != 2 && spin_trylock_irqsave(&g_tlb_lock, &fl)) break;
#else
        if (spin_trylock_irqsave(&g_tlb_lock, &fl)) break;
#endif
        vmm_tlb_poll_local();
        cpu_relax();
        if ((++lock_spins & 1023u) == 0u && lock_t0 != 0ULL && !kernel_panic_is_active()) {
            if (apic_elapsed_us(lock_t0) >= timeout_us) {
                CpuLocal *cur_c = this_cpu();
                uint32_t cidx = (cur_c && cur_c->self == cur_c) ? cur_c->cpu_index : 0u;
#ifdef DIMON_SELFTEST
                if (inject_mode == 0) {
                    kernel_panic("TLB shootdown timeout waiting for g_tlb_lock on cpu=%u",
                                 (unsigned)cidx);
                }
#endif
                if (lock_retries < TLB_SHOOTDOWN_MAX_RETRIES) {
                    lock_retries++;
                    serial_printf("[WARN] TLB shootdown timeout acquiring g_tlb_lock on cpu=%u (retry %u/%u)\n",
                                  (unsigned)cidx, (unsigned)lock_retries,
                                  (unsigned)TLB_SHOOTDOWN_MAX_RETRIES);
                    lock_t0 = apic_time_stamp();
                } else {
                    atomic_fetch_add_acq_rel(&g_tlb_lock_timeouts, 1ULL);
                    serial_printf("[ERROR] TLB shootdown failed acquiring g_tlb_lock on cpu=%u after %u retries; quarantining frames\n",
                                  (unsigned)cidx, (unsigned)TLB_SHOOTDOWN_MAX_RETRIES);
                    if (is_kern || vmm_current_cr3() == as->pml4_phys) {
                        tlb_flush_local_range(start_va, pages, is_global);
                    }
                    return -1;
                }
            }
        }
    }

    /* Read self_idx AFTER acquiring g_tlb_lock (IF=0, preemption disabled) so a
     * prior migration cannot compute a stale self exclusion mask. */
    CpuLocal *self = this_cpu();
    uint32_t self_idx = (self && self->self == self && self->cpu_index < SMP_MAX_CPUS)
                        ? self->cpu_index : 0u;

    uint64_t online = smp_online_mask();
    uint64_t targets = is_kern
                       ? (online & ~(1ULL << self_idx))
                       : (atomic_load_acquire(&as->active_cpus) & online & ~(1ULL << self_idx));
#ifdef DIMON_SELFTEST
    if (inject_mode == 1) {
        /* Force an unacked phantom target bit (offline slot) to exercise the
         * real IPI retry loop, timeout counter, and frame quarantine path. */
        targets |= (1ULL << (SMP_MAX_CPUS - 1u));
    }
#endif

    uint64_t seq = 0ULL;
    if (targets != 0ULL) {
        seq = ++g_tlb_seq;
        for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
            if ((targets & (1ULL << i)) == 0ULL) continue;
            TlbMailbox *mb = &g_tlb_mailboxes[i];
            int prev_unacked = (atomic_load_acquire(&mb->ack_seq) != atomic_load_relaxed(&mb->req_seq));
            if (prev_unacked) {
                /* Upgrade to full global flush if CPU i missed an earlier shootdown. */
                mb->pml4_phys = 0ULL;
                mb->as_ptr    = NULL;
                mb->start_va  = 0;
                mb->pages     = 0;
                mb->is_global = 1;
            } else {
                mb->pml4_phys = is_kern ? 0ULL : as->pml4_phys;
                /* Never store as_ptr on full-AS destroy flushes (pages == 0) so a
                 * late-waking CPU after a timeout can never dereference a freed AS. */
                mb->as_ptr    = (is_kern || pages == 0u) ? NULL : as;
                mb->start_va  = start_va;
                mb->pages     = pages;
                mb->is_global = is_global;
            }
            atomic_store_release(&mb->req_seq, seq);
        }
        /* Strictly directed IPIs to target mask — never broadcast shorthand (S0.2). */
        (void)smp_send_ipi_mask(targets, APIC_VEC_IPI_TLB);
    }

    /* Flush local CPU while target CPUs service their IPIs in parallel. */
    if (is_kern || vmm_current_cr3() == as->pml4_phys) {
        tlb_flush_local_range(start_va, pages, is_global);
    }

    int shootdown_rc = 0;
    if (targets != 0ULL) {
        uint64_t ack_t0 = apic_time_stamp();
        uint32_t ack_spins = 0u;
        uint32_t ack_retries = 0u;
        uint64_t pending = targets;
        while (pending != 0ULL) {
            vmm_tlb_poll_local();
            uint64_t still = 0ULL;
            for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
                if ((pending & (1ULL << i)) == 0ULL) continue;
                if (atomic_load_acquire(&g_tlb_mailboxes[i].ack_seq) != seq) {
                    still |= (1ULL << i);
                }
            }
            pending = still;
            if (pending == 0ULL) break;
            cpu_relax();
            if ((++ack_spins & 1023u) == 0u && ack_t0 != 0ULL && !kernel_panic_is_active()) {
                if (apic_elapsed_us(ack_t0) >= timeout_us) {
#ifdef DIMON_SELFTEST
                    if (inject_mode == 0) {
                        kernel_panic("TLB shootdown ack timeout on cpu=%u: seq=%llu pending_mask=0x%llX",
                                     (unsigned)self_idx, (unsigned long long)seq,
                                     (unsigned long long)pending);
                    }
#endif
                    if (ack_retries < TLB_SHOOTDOWN_MAX_RETRIES) {
                        ack_retries++;
                        atomic_fetch_add_acq_rel(&g_tlb_ipi_retries, 1ULL);
                        serial_printf("[WARN] TLB shootdown ack timeout on cpu=%u: seq=%llu pending=0x%llX (retry IPI %u/%u)\n",
                                      (unsigned)self_idx, (unsigned long long)seq,
                                      (unsigned long long)pending,
                                      (unsigned)ack_retries, (unsigned)TLB_SHOOTDOWN_MAX_RETRIES);
                        (void)smp_send_ipi_mask(pending, APIC_VEC_IPI_TLB);
                        ack_t0 = apic_time_stamp();
                    } else {
                        atomic_fetch_add_acq_rel(&g_tlb_ack_timeouts, 1ULL);
                        serial_printf("[ERROR] TLB shootdown ack failed on cpu=%u after %u IPI retries: seq=%llu pending=0x%llX; quarantining frames\n",
                                      (unsigned)self_idx, (unsigned)TLB_SHOOTDOWN_MAX_RETRIES,
                                      (unsigned long long)seq, (unsigned long long)pending);
                        shootdown_rc = -1;
                        break;
                    }
                }
            }
        }
    }

    spin_unlock_irqrestore(&g_tlb_lock, fl);
    return shootdown_rc;
}
static int             g_pat_supported     = 0;
static uint64_t        g_pat_msr_val       = 0;
static uintptr_t       g_guard_saved[8];
static size_t          g_guard_saved_count = 0;
static uintptr_t       g_lfb_virt_saved    = 0;
static uint64_t        g_user_global_pages     = 0;
static uint64_t        g_user_global_max_pages = 0;

int mm_user_budget_reserve(uint64_t pages) {
    if (pages == 0) return 0;
    uintptr_t irq = spin_lock_irqsave(&g_budget_lock);
    if (pages > g_user_global_max_pages ||
        g_user_global_pages > g_user_global_max_pages - pages) {
        spin_unlock_irqrestore(&g_budget_lock, irq);
        return -1;
    }
    g_user_global_pages += pages;
    spin_unlock_irqrestore(&g_budget_lock, irq);
    return 0;
}

void mm_user_budget_release(uint64_t pages) {
    if (pages == 0) return;
    uintptr_t irq = spin_lock_irqsave(&g_budget_lock);
    if (pages >= g_user_global_pages) g_user_global_pages = 0;
    else g_user_global_pages -= pages;
    spin_unlock_irqrestore(&g_budget_lock, irq);
}

uint64_t mm_user_global_pages(void) {
    uintptr_t irq = spin_lock_irqsave(&g_budget_lock);
    uint64_t v = g_user_global_pages;
    spin_unlock_irqrestore(&g_budget_lock, irq);
    return v;
}

uint64_t mm_user_global_max_pages(void) {
    uintptr_t irq = spin_lock_irqsave(&g_budget_lock);
    uint64_t v = g_user_global_max_pages;
    spin_unlock_irqrestore(&g_budget_lock, irq);
    return v;
}

void mm_set_user_global_max_pages(uint64_t max_pages) {
    uintptr_t irq = spin_lock_irqsave(&g_budget_lock);
    g_user_global_max_pages = max_pages;
    spin_unlock_irqrestore(&g_budget_lock, irq);
}

#define VMM_USER_ALLOWED_FLAGS (PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_PWT | PTE_PCD | PTE_OWNED | PTE_NX)

uint64_t vmm_hhdm_size(void) { return g_hhdm_mapped_size; }

int vmm_pat_supported(void) { return g_pat_supported; }
uint64_t vmm_pat_msr_value(void) { return g_pat_msr_val; }

int vmm_hhdm_range_mapped(uint64_t phys_addr, size_t len) {
    if (g_phys_map_offset == 0 || len == 0) return 0;
    if ((uint64_t)len > UINT64_MAX - phys_addr) return 0;
    uint64_t end = phys_addr + (uint64_t)len;
    for (uint32_t i = 0; i < g_hhdm_span_count; i++) {
        if (phys_addr >= g_hhdm_spans[i].start && end <= g_hhdm_spans[i].end) {
            return 1;
        }
    }
    return 0;
}

int vmm_phys_intersects_ram(uint64_t phys_addr, uint64_t len) {
    if (len == 0) return 0;
    if (len > UINT64_MAX - phys_addr) return 1;
    uint64_t ps = phys_addr & PAGE_MASK;
    uint64_t end = phys_addr + len;
    if (end > UINT64_MAX - (PAGE_SIZE - 1ULL)) return 1;
    uint64_t pe = (end + PAGE_SIZE - 1ULL) & PAGE_MASK;
    if (pe <= ps) return 1;

    for (uint32_t i = 0; i < g_hhdm_span_count; i++) {
        if (ps < g_hhdm_spans[i].end && pe > g_hhdm_spans[i].start) {
            return 1;
        }
    }
    for (uint32_t i = 0; i < g_pmm_usable_count; i++) {
        if (ps < g_pmm_usable[i].end && pe > g_pmm_usable[i].start) {
            return 1;
        }
    }
    return 0;
}

#ifdef DIMON_SELFTEST
uint32_t vmm_hhdm_span_count(void) {
    return g_hhdm_span_count;
}

int vmm_hhdm_get_span(uint32_t idx, uint64_t *out_start, uint64_t *out_end) {
    if (idx >= g_hhdm_span_count || !out_start || !out_end) return -1;
    *out_start = g_hhdm_spans[idx].start;
    *out_end   = g_hhdm_spans[idx].end;
    return 0;
}
#endif

void *vmm_phys_to_hhdm(uint64_t phys_addr) {
    if (!vmm_hhdm_range_mapped(phys_addr, 1u)) return NULL;
    return (void *)(uintptr_t)(HHDM_VIRT_BASE + phys_addr);
}

static void vmm_program_pat(void) {
    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    if ((d1 & (1u << 16)) != 0u) {
        uint64_t pat = MSR_IA32_PAT_VALUE;
        uint32_t lo = (uint32_t)(pat & 0xFFFFFFFFULL);
        uint32_t hi = (uint32_t)(pat >> 32);
        __asm__ volatile("wrmsr" : : "c"(MSR_IA32_PAT), "a"(lo), "d"(hi) : "memory");
        uint32_t rlo = 0, rhi = 0;
        __asm__ volatile("rdmsr" : "=a"(rlo), "=d"(rhi) : "c"(MSR_IA32_PAT));
        g_pat_msr_val   = ((uint64_t)rhi << 32) | rlo;
        g_pat_supported = 1;
        serial_printf("[VMM] IA32_PAT programmed: 0x%016llX (PAT[0]=WB PAT[3]=UC PAT[4]=WC)\n",
                      (unsigned long long)g_pat_msr_val);
    } else {
        g_pat_supported = 0;
        g_pat_msr_val   = 0;
        serial_printf("[WARN] CPU lacks PAT (CPUID.01H:EDX[16]); MMIO WC requests will use UC.\n");
    }
}

static inline int is_canonical_va(uint64_t v) {
    uint64_t top = v >> 47;
    return (top == 0ULL || top == 0x1FFFFULL);
}

static uint64_t alloc_zero_table(void) {
    /* Before CR3 switches to our HHDM page tables, boot.S identity-maps only 0..4 GiB. */
    uint64_t pa = (g_phys_map_offset == 0)
                  ? pmm_alloc_frame_range(0x100000ULL, PMM_BOOT_IDENT_LIMIT)
                  : pmm_alloc_frame();
    if (!pa) {
        serial_printf("[VMM] FATAL: out of physical frames for page table!\n");
        for (;;) { cli(); hlt(); }
    }
    memset(phys_to_virt(pa), 0, PAGE_SIZE);
    return pa;
}

static uint64_t alloc_zero_user_table(void) {
    if (g_phys_map_offset == 0) return 0;
    uint64_t pa = pmm_alloc_frame();
    if (!pa) return 0;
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

static int vmm_map_page_locked(uintptr_t virt, uint64_t phys, uint64_t flags) {
    /* Enforce W^X invariant: never map a page both writable and executable. */
    if ((flags & PTE_WRITABLE) && !(flags & PTE_NX)) {
        flags |= PTE_NX;
    }
    uint64_t *pte = vmm_get_pte(virt, 1);
    if (!pte) return -1;
    *pte = (phys & PTE_ADDR_MASK) | (flags & ~PTE_ADDR_MASK) | PTE_PRESENT;
    if (g_phys_map_offset != 0) invlpg(virt);
    return 0;
}

static void vmm_unmap_page_locked(uintptr_t virt) {
    uint64_t *pte = vmm_get_pte(virt, 0);
    if (pte && (*pte & PTE_PRESENT)) {
        *pte = 0;
        if (g_phys_map_offset != 0) invlpg(virt);
    }
}

int vmm_map_page(uintptr_t virt, uint64_t phys, uint64_t flags) {
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    int rc = vmm_map_page_locked(virt, phys, flags);
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    return rc;
}

void vmm_unmap_page(uintptr_t virt) {
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    vmm_unmap_page_locked(virt);
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
}

static uint64_t vmm_query_pte_in_full(uint64_t pml4_phys, uintptr_t virt, int *out_is_4k) {
    if (out_is_4k) *out_is_4k = 0;
    if (!pml4_phys) return 0;
    uint64_t v = (uint64_t)virt;
    if (!is_canonical_va(v)) return 0;
    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;
    uint64_t idx1 = (v >> 12) & 0x1FFu;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) return 0;
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (!(pdpt[idx3] & PTE_PRESENT)) return 0;
    if (pdpt[idx3] & PTE_PS) return pdpt[idx3];
    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    if (!(pd[idx2] & PTE_PRESENT)) return 0;
    if (pd[idx2] & PTE_PS) return pd[idx2];
    uint64_t *pt = (uint64_t *)phys_to_virt(pd[idx2] & PTE_ADDR_MASK);
    if (out_is_4k) *out_is_4k = 1;
    return pt[idx1];
}

static uint64_t vmm_query_pte_in(uint64_t pml4_phys, uintptr_t virt) {
    return vmm_query_pte_in_full(pml4_phys, virt, NULL);
}

static inline int mmio_bmp_test(uint64_t pg) {
    return (g_mmio_bmp[pg >> 3] >> (pg & 7u)) & 1;
}

static inline void mmio_bmp_set_range(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        uint64_t p = start + i;
        g_mmio_bmp[p >> 3] |= (uint8_t)(1u << (p & 7u));
    }
}

static inline void mmio_bmp_clear_range(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        uint64_t p = start + i;
        g_mmio_bmp[p >> 3] &= (uint8_t)~(1u << (p & 7u));
    }
}

static int mmio_bmp_find_free(uint64_t count, uint64_t *out_base) {
    if (count == 0 || count > MMIO_TOTAL_PAGES || !out_base) return -1;
    uint64_t run = 0;
    uint64_t start = 0;
    uint64_t p = 0;
    while (p < MMIO_TOTAL_PAGES) {
        if (run == 0 && (p & 7u) == 0 && g_mmio_bmp[p >> 3] == 0xFFu) {
            p += 8ULL;
            continue;
        }
        if (!mmio_bmp_test(p)) {
            if (run == 0) start = p;
            run++;
            if (run == count) {
                *out_base = start;
                return 0;
            }
        } else {
            run = 0;
        }
        p++;
    }
    return -1;
}

void *vmm_map_mmio(uint64_t phys, size_t size, VmmCacheType cache_type) {
    if (size == 0 || size > MMIO_MAX_SINGLE) return NULL;
    if (cache_type != VMM_CACHE_UC && cache_type != VMM_CACHE_WC) return NULL;
    if (phys > PTE_ADDR_MASK || (uint64_t)size > UINT64_MAX - phys) return NULL;

    uint64_t phys_base = phys & PAGE_MASK;
    uint64_t off       = phys & (PAGE_SIZE - 1ULL);
    if ((uint64_t)size > UINT64_MAX - off - PAGE_SIZE) return NULL;
    uint64_t map_bytes = (off + (uint64_t)size + PAGE_SIZE - 1ULL) & PAGE_MASK;
    if (map_bytes == 0 || phys_base + map_bytes - PAGE_SIZE > PTE_ADDR_MASK) return NULL;

    /* S0.2: MMIO mappings must never alias HHDM WB RAM or PMM-managed frames. */
    if (vmm_phys_intersects_ram(phys_base, map_bytes)) {
        serial_printf("[VMM] REJECT vmm_map_mmio: phys [0x%llX..0x%llX) intersects RAM/HHDM\n",
                      (unsigned long long)phys_base, (unsigned long long)(phys_base + map_bytes));
        return NULL;
    }

    uint64_t pages       = map_bytes / PAGE_SIZE;
    uint64_t alloc_pages = pages + 1ULL; /* includes 1 trailing unmapped guard page */

    /* Never set PTE_USER; always RW+NX with explicit UC or PAT WC cache attribute. */
    uint64_t cache_flags = (cache_type == VMM_CACHE_WC && g_pat_supported)
                           ? PTE_PAT
                           : (PTE_PCD | PTE_PWT);
    uint64_t flags = PTE_WRITABLE | PTE_NX | cache_flags;

    uintptr_t irq = spin_lock_irqsave(&g_mmio_lock);
    uint32_t alloc_idx = MMIO_MAX_ALLOCS;
    for (uint32_t i = 0; i < MMIO_MAX_ALLOCS; i++) {
        if (!g_mmio_allocs[i].in_use) {
            alloc_idx = i;
            break;
        }
    }
    if (alloc_idx >= MMIO_MAX_ALLOCS) {
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        serial_printf("[VMM] REJECT vmm_map_mmio: allocation table full (%u active)\n",
                      (unsigned)MMIO_MAX_ALLOCS);
        return NULL;
    }

    uint64_t base_page = 0;
    if (mmio_bmp_find_free(alloc_pages, &base_page) != 0) {
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return NULL;
    }
    mmio_bmp_set_range(base_page, alloc_pages);

    uintptr_t va_base = (uintptr_t)(MMIO_VIRT_BASE + base_page * PAGE_SIZE);
    uintptr_t kirq = spin_lock_irqsave(&g_vmm_kernel_lock);
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t *pte = vmm_get_pte(va_base + (uintptr_t)(i * PAGE_SIZE), 1);
        if (!pte) {
            for (uint64_t u = 0; u < i; u++) {
                uintptr_t uva = va_base + (uintptr_t)(u * PAGE_SIZE);
                uint64_t *upte = vmm_get_pte(uva, 0);
                if (upte && (*upte & PTE_PRESENT)) {
                    *upte = 0;
                    if (g_phys_map_offset != 0) invlpg(uva);
                }
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, kirq);
            mmio_bmp_clear_range(base_page, alloc_pages);
            spin_unlock_irqrestore(&g_mmio_lock, irq);
            return NULL;
        }
        *pte = ((phys_base + i * PAGE_SIZE) & PTE_ADDR_MASK) | (flags & ~PTE_ADDR_MASK) | PTE_PRESENT;
        if (g_phys_map_offset != 0) invlpg(va_base + (uintptr_t)(i * PAGE_SIZE));
    }
    /* Ensure trailing guard page is unmapped. */
    uintptr_t guard_va = va_base + (uintptr_t)(pages * PAGE_SIZE);
    uint64_t *gpte = vmm_get_pte(guard_va, 0);
    if (gpte && (*gpte & PTE_PRESENT)) {
        *gpte = 0;
        if (g_phys_map_offset != 0) invlpg(guard_va);
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, kirq);

    void *ret_va = (void *)(va_base + (uintptr_t)off);
    g_mmio_allocs[alloc_idx].orig_va   = (uint64_t)(uintptr_t)ret_va;
    g_mmio_allocs[alloc_idx].orig_size = size;
    g_mmio_allocs[alloc_idx].base_page = base_page;
    g_mmio_allocs[alloc_idx].pages     = pages;
    g_mmio_allocs[alloc_idx].in_use    = 1u;

    spin_unlock_irqrestore(&g_mmio_lock, irq);
    return ret_va;
}

int vmm_unmap_mmio(void *va, size_t size) {
    if (!va || size == 0 || size > MMIO_MAX_SINGLE) return -1;
    uint64_t v = (uint64_t)(uintptr_t)va;
    if (v < MMIO_VIRT_BASE || v >= MMIO_VIRT_BASE + MMIO_VIRT_SIZE) return -1;

    /* S0.3: Accept ONLY an exact (va, size) pair recorded by vmm_map_mmio().
     * Keep the bitmap range and tracking slot reserved (in_use=2) until after
     * the cross-CPU TLB shootdown completes so no CPU can reuse the VA early. */
    uintptr_t irq = spin_lock_irqsave(&g_mmio_lock);
    uint32_t alloc_idx = MMIO_MAX_ALLOCS;
    for (uint32_t i = 0; i < MMIO_MAX_ALLOCS; i++) {
        if (g_mmio_allocs[i].in_use == 1u &&
            g_mmio_allocs[i].orig_va == v &&
            g_mmio_allocs[i].orig_size == size) {
            alloc_idx = i;
            break;
        }
    }
    if (alloc_idx >= MMIO_MAX_ALLOCS) {
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return -1;
    }

    uint64_t base_page   = g_mmio_allocs[alloc_idx].base_page;
    uint64_t pages       = g_mmio_allocs[alloc_idx].pages;
    uint64_t alloc_pages = pages + 1ULL;
    uint64_t va_base     = MMIO_VIRT_BASE + base_page * PAGE_SIZE;
    g_mmio_allocs[alloc_idx].in_use = 2u; /* unmapping in progress */
    spin_unlock_irqrestore(&g_mmio_lock, irq);

    /* Clear PTEs under g_vmm_kernel_lock, then release before cross-CPU shootdown. */
    uintptr_t kirq = spin_lock_irqsave(&g_vmm_kernel_lock);
    for (uint64_t i = 0; i < pages; i++) {
        uintptr_t pva = (uintptr_t)(va_base + i * PAGE_SIZE);
        uint64_t *pte = vmm_get_pte(pva, 0);
        if (pte && (*pte & PTE_PRESENT)) {
            *pte = 0;
        }
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, kirq);

    /* S0.3 / F.4 / S0.4: Shoot down stale MMIO TLB entries across all online CPUs
     * BEFORE releasing the MMIO virtual window bitmap back to future callers.
     * On shootdown failure, keep the MMIO VA range permanently quarantined. */
    if (vmm_tlb_shootdown(NULL, (uintptr_t)va_base, (size_t)pages, 0) != 0) {
        irq = spin_lock_irqsave(&g_mmio_lock);
        g_mmio_allocs[alloc_idx].in_use = 3u; /* quarantined VA range */
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return -1;
    }

    irq = spin_lock_irqsave(&g_mmio_lock);
    mmio_bmp_clear_range(base_page, alloc_pages);
    g_mmio_allocs[alloc_idx].in_use    = 0u;
    g_mmio_allocs[alloc_idx].orig_va   = 0ULL;
    g_mmio_allocs[alloc_idx].orig_size = 0u;
    g_mmio_allocs[alloc_idx].base_page = 0ULL;
    g_mmio_allocs[alloc_idx].pages     = 0ULL;
    spin_unlock_irqrestore(&g_mmio_lock, irq);
    return 0;
}

uint64_t vmm_query_pte(uintptr_t virt) {
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    uint64_t pte = vmm_query_pte_in(g_pml4_phys, virt);
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    return pte;
}

uint64_t vmm_virt_to_phys(uintptr_t virt) {
    uint64_t pte = vmm_query_pte(virt);
    if (!(pte & PTE_PRESENT)) return 0;
    if (pte & PTE_PS) {
        return (pte & (PTE_ADDR_MASK & ~0x1FFFFFULL)) | ((uint64_t)virt & 0x1FFFFFULL);
    }
    return (pte & PTE_ADDR_MASK) | ((uint64_t)virt & (PAGE_SIZE - 1ULL));
}

static void vmm_map_2m(uintptr_t virt, uint64_t phys, uint64_t flags) {
    if ((flags & PTE_WRITABLE) && !(flags & PTE_NX)) {
        flags |= PTE_NX;
    }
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
    pd[idx2] = (phys & ~0x1FFFFFULL) | (flags & ~PTE_ADDR_MASK) | PTE_PS | PTE_PRESENT;
}

static int is_guard_page(uintptr_t va, const uintptr_t *guards, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (va == (guards[i] & PAGE_MASK)) return 1;
    }
    return 0;
}

static void format_perm_str(uint64_t pte, char out[4]) {
    if (!(pte & PTE_PRESENT)) {
        out[0] = '-'; out[1] = '-'; out[2] = '-'; out[3] = '\0';
        return;
    }
    out[0] = 'R';
    out[1] = (pte & PTE_WRITABLE) ? 'W' : '-';
    out[2] = (pte & PTE_NX) ? '-' : 'X';
    out[3] = '\0';
}

static void log_region_perm(const char *label, uintptr_t va) {
    int is_4k = 0;
    uint64_t pte = vmm_query_pte_in_full(g_pml4_phys, va, &is_4k);
    char perm[4];
    format_perm_str(pte, perm);
    if (!(pte & PTE_PRESENT)) {
        serial_printf("  %s @ 0x%016llX  %s  (UNMAPPED)\n",
                      label, (unsigned long long)va, perm);
    } else {
        const char *cache_str = "";
        if (is_4k && (pte & PTE_PAT) && !(pte & (PTE_PCD | PTE_PWT))) {
            cache_str = " PAT=WC";
        } else if ((pte & (PTE_PCD | PTE_PWT)) == (PTE_PCD | PTE_PWT)) {
            cache_str = " UC";
        } else if (pte & PTE_PCD) {
            cache_str = " PCD=1";
        }
        serial_printf("  %s @ 0x%016llX  %s  (P=1 W=%u NX=%u%s)\n",
                      label, (unsigned long long)va, perm,
                      (unsigned)((pte >> 1) & 1u),
                      (unsigned)((pte >> 63) & 1u),
                      cache_str);
    }
}

/* ---------------- Paged Kernel Heap Backend (RW+NX) ---------------- */
static size_t g_heap_mapped = 0;

void *vmm_heap_base(void) {
    return (void *)(uintptr_t)KHEAP_VIRT_BASE;
}

size_t vmm_heap_size(void) {
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    size_t v = g_heap_mapped;
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    return v;
}

size_t vmm_heap_grow(size_t min_bytes) {
    if (min_bytes == 0) return 0;
    size_t pages = (min_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (pages < 16) pages = 16; /* grow in >= 64 KiB chunks */

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    size_t add_bytes = pages * (size_t)PAGE_SIZE;
    if (g_heap_mapped >= KHEAP_MAX_SIZE || add_bytes > (size_t)(KHEAP_MAX_SIZE - g_heap_mapped)) {
        spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        return 0;
    }

    size_t mapped_now = 0;
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) break;
        uintptr_t va = (uintptr_t)(KHEAP_VIRT_BASE + g_heap_mapped);
        if (vmm_map_page_locked(va, pa, PTE_WRITABLE | PTE_NX) != 0) {
            pmm_free_frame(pa);
            break;
        }
        g_heap_mapped += (size_t)PAGE_SIZE;
        mapped_now += (size_t)PAGE_SIZE;
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    return mapped_now;
}

/* ---------------- Guarded Thread Stack Allocator (RW+NX) ---------------- */
#define KSTACK_SLOT_STRIDE (32ULL * 1024ULL) /* 4K guard + 16K stack + 12K buffer */
#define KSTACK_MAX_SLOTS   32                /* 32 * 32 KiB = 1 MiB (fits below KSTACK_AP_BASE) */
static void  *g_slot_stacks[KSTACK_MAX_SLOTS];
static size_t g_slot_stack_pages[KSTACK_MAX_SLOTS];

void *vmm_alloc_thread_stack(int slot, size_t stack_bytes) {
    if (slot <= 0 || slot >= KSTACK_MAX_SLOTS) return NULL;
    size_t pages = (stack_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if ((pages + 1) * PAGE_SIZE > KSTACK_SLOT_STRIDE) return NULL;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    if (g_slot_stacks[slot]) {
        void *existing = g_slot_stacks[slot];
        spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        return existing;
    }

    uintptr_t slot_base  = (uintptr_t)(KSTACK_VIRT_BASE + (uint64_t)slot * KSTACK_SLOT_STRIDE);
    uintptr_t guard_va   = slot_base;             /* intentionally left unmapped */
    uintptr_t stack_base = slot_base + PAGE_SIZE; /* mapped stack starts above guard */

    vmm_unmap_page_locked(guard_va);
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) {
            for (size_t j = 0; j < i; j++) {
                uintptr_t va = stack_base + j * PAGE_SIZE;
                uint64_t pte = vmm_query_pte_in(g_pml4_phys, va);
                vmm_unmap_page_locked(va);
                if (pte & PTE_PRESENT) pmm_free_frame(pte & PTE_ADDR_MASK);
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return NULL;
        }
        if (vmm_map_page_locked(stack_base + i * PAGE_SIZE, pa, PTE_WRITABLE | PTE_NX) != 0) {
            pmm_free_frame(pa);
            for (size_t j = 0; j < i; j++) {
                uintptr_t va = stack_base + j * PAGE_SIZE;
                uint64_t pte = vmm_query_pte_in(g_pml4_phys, va);
                vmm_unmap_page_locked(va);
                if (pte & PTE_PRESENT) pmm_free_frame(pte & PTE_ADDR_MASK);
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return NULL;
        }
        memset((void *)(stack_base + i * PAGE_SIZE), 0, PAGE_SIZE);
    }

    g_slot_stacks[slot] = (void *)stack_base;
    g_slot_stack_pages[slot] = pages;
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    serial_printf("[VMM] Thread slot %d stack @ %p..%p (RW+NX, guard unmapped @ %p)\n",
                  slot, (void *)stack_base, (void *)(stack_base + pages * PAGE_SIZE),
                  (void *)guard_va);
    return (void *)stack_base;
}

void vmm_free_thread_stack(int slot) {
    if (slot <= 0 || slot >= KSTACK_MAX_SLOTS) return;
    uint64_t freed_pas[8];
    size_t   freed_cnt = 0;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    if (!g_slot_stacks[slot]) {
        spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        return;
    }
    uintptr_t stack_base = (uintptr_t)g_slot_stacks[slot];
    size_t pages = g_slot_stack_pages[slot];
    for (size_t i = 0; i < pages; i++) {
        uintptr_t va = stack_base + i * PAGE_SIZE;
        uint64_t pte = vmm_query_pte_in(g_pml4_phys, va);
        vmm_unmap_page_locked(va);
        if ((pte & PTE_PRESENT) && freed_cnt < 8u) {
            freed_pas[freed_cnt++] = pte & PTE_ADDR_MASK;
        }
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);

    /* F.4 / S0.4: Complete cross-CPU TLB shootdown BEFORE returning stack frames
     * to PMM; on timeout, quarantine frames so they are never reused. */
    int sd_rc = vmm_tlb_shootdown(NULL, stack_base, pages, 0);

    for (size_t i = 0; i < freed_cnt; i++) {
        if (sd_rc == 0) {
            pmm_free_frame(freed_pas[i]);
        } else {
            pmm_quarantine_frame(freed_pas[i]);
        }
    }

    irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    g_slot_stacks[slot] = NULL;
    g_slot_stack_pages[slot] = 0;
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
}

/* Dedicated permanent guarded stack region for AP kernel + IST stacks inside KSTACK_VIRT_BASE
 * (1 MiB above thread slots 0..15, sharing pre-allocated PML4[320]). */
#define KSTACK_AP_BASE      (KSTACK_VIRT_BASE + 0x00100000ULL)
#define KSTACK_AP_STRIDE    (32ULL * 1024ULL) /* 4K unmapped guard + up to 28K stack */
#define KSTACK_AP_MAX_SLOTS 512u
static uint32_t g_ap_stack_next = 0;

void *vmm_alloc_guarded_stack(size_t stack_bytes, uintptr_t *out_guard_va) {
    if (out_guard_va) *out_guard_va = 0;
    if (stack_bytes == 0 || g_phys_map_offset == 0) return NULL;
    size_t pages = (stack_bytes + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if ((pages + 1ULL) * PAGE_SIZE > KSTACK_AP_STRIDE) return NULL;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    if (g_ap_stack_next >= KSTACK_AP_MAX_SLOTS) {
        spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        return NULL;
    }
    uint32_t slot = g_ap_stack_next++;

    uintptr_t slot_base  = (uintptr_t)(KSTACK_AP_BASE + (uint64_t)slot * KSTACK_AP_STRIDE);
    uintptr_t guard_va   = slot_base;
    uintptr_t stack_base = slot_base + PAGE_SIZE;

    vmm_unmap_page_locked(guard_va);
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = pmm_alloc_frame();
        if (!pa) {
            for (size_t j = 0; j < i; j++) {
                uintptr_t va = stack_base + j * PAGE_SIZE;
                uint64_t pte = vmm_query_pte_in(g_pml4_phys, va);
                vmm_unmap_page_locked(va);
                if (pte & PTE_PRESENT) pmm_free_frame(pte & PTE_ADDR_MASK);
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return NULL;
        }
        if (vmm_map_page_locked(stack_base + i * PAGE_SIZE, pa, PTE_WRITABLE | PTE_NX) != 0) {
            pmm_free_frame(pa);
            for (size_t j = 0; j < i; j++) {
                uintptr_t va = stack_base + j * PAGE_SIZE;
                uint64_t pte = vmm_query_pte_in(g_pml4_phys, va);
                vmm_unmap_page_locked(va);
                if (pte & PTE_PRESENT) pmm_free_frame(pte & PTE_ADDR_MASK);
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return NULL;
        }
        memset((void *)(stack_base + i * PAGE_SIZE), 0, PAGE_SIZE);
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);

    if (out_guard_va) *out_guard_va = guard_va;
    return (void *)stack_base;
}

uint64_t vmm_create_trampoline_pml4(uint64_t tramp_phys) {
    if (g_phys_map_offset == 0 || !g_pml4_phys) return 0;
    if (tramp_phys < PAGE_SIZE || tramp_phys >= 0xA0000ULL) return 0;
    if ((tramp_phys & (PAGE_SIZE - 1ULL)) != 0ULL) return 0;

    /* Temporary PML4 MUST reside below 4 GiB because 32-bit trampoline loads CR3. */
    uint64_t pml4_pa = pmm_alloc_frame_range(0x100000ULL, PMM_BOOT_IDENT_LIMIT);
    uint64_t pdpt_pa = pmm_alloc_frame_range(0x100000ULL, PMM_BOOT_IDENT_LIMIT);
    uint64_t pd_pa   = pmm_alloc_frame_range(0x100000ULL, PMM_BOOT_IDENT_LIMIT);
    uint64_t pt_pa   = pmm_alloc_frame_range(0x100000ULL, PMM_BOOT_IDENT_LIMIT);
    if (!pml4_pa || !pdpt_pa || !pd_pa || !pt_pa) {
        if (pml4_pa) pmm_free_frame(pml4_pa);
        if (pdpt_pa) pmm_free_frame(pdpt_pa);
        if (pd_pa)   pmm_free_frame(pd_pa);
        if (pt_pa)   pmm_free_frame(pt_pa);
        return 0;
    }

    uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_pa);
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pdpt_pa);
    uint64_t *pd   = (uint64_t *)phys_to_virt(pd_pa);
    uint64_t *pt   = (uint64_t *)phys_to_virt(pt_pa);
    memset(pml4, 0, PAGE_SIZE);
    memset(pdpt, 0, PAGE_SIZE);
    memset(pd,   0, PAGE_SIZE);
    memset(pt,   0, PAGE_SIZE);

    /* Share the higher half (PML4[256..511]) with the master kernel PML4. */
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    const uint64_t *k_pml4 = (const uint64_t *)phys_to_virt(g_pml4_phys);
    for (uint64_t i = 256u; i < 512u; i++) {
        pml4[i] = k_pml4[i];
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);

    /* Identity-map ONLY the single 4 KiB trampoline page as R-X (P=1, W=0, NX=0).
     * Master kernel PML4[0] is never touched and remains strictly unmapped. */
    uint64_t pt_idx = (tramp_phys >> 12) & 0x1FFu;
    pml4[0]    = pdpt_pa | PTE_PRESENT | PTE_WRITABLE;
    pdpt[0]    = pd_pa   | PTE_PRESENT | PTE_WRITABLE;
    pd[0]      = pt_pa   | PTE_PRESENT | PTE_WRITABLE;
    pt[pt_idx] = (tramp_phys & PTE_ADDR_MASK) | PTE_PRESENT;

    return pml4_pa;
}

/* ---------------- Dedicated W^X NAPP64 Region ----------------
 * Step 1: vmm_napp_begin_load() maps needed pages as RW+NX for copying.
 * Step 2: vmm_napp_finish_load() remaps code pages as RX and keeps data RW+NX.
 * No page is ever mapped RWX at the same time. */
#define NAPP_MAX_PAGES (NAPP_MAX_SIZE / PAGE_SIZE)
static uint64_t g_napp_frames[NAPP_MAX_PAGES];
static size_t   g_napp_mapped_pages = 0;

static void vmm_napp_unload_locked(void) {
    for (size_t i = 0; i < g_napp_mapped_pages; i++) {
        vmm_unmap_page_locked((uintptr_t)(NAPP_VIRT_BASE + i * PAGE_SIZE));
    }
    g_napp_mapped_pages = 0;
}

void vmm_napp_unload(void) {
    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    size_t prev_pages = g_napp_mapped_pages;
    vmm_napp_unload_locked();
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    if (prev_pages > 0) {
        if (vmm_tlb_shootdown(NULL, (uintptr_t)NAPP_VIRT_BASE, prev_pages, 0) != 0) {
            irq = spin_lock_irqsave(&g_vmm_kernel_lock);
            for (size_t i = 0; i < prev_pages && i < NAPP_MAX_PAGES; i++) {
                if (g_napp_frames[i]) {
                    pmm_quarantine_frame(g_napp_frames[i]);
                    g_napp_frames[i] = 0;
                }
            }
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        }
    }
}

void *vmm_napp_begin_load(size_t image_size) {
    if (image_size == 0 || image_size > NAPP_MAX_SIZE) return NULL;
    size_t pages = (image_size + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    if (pages > NAPP_MAX_PAGES) return NULL;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    /* Unmap any previously active app pages first so nothing remains executable. */
    vmm_napp_unload_locked();

    for (size_t i = 0; i < pages; i++) {
        if (!g_napp_frames[i]) {
            uint64_t pa = pmm_alloc_frame();
            if (!pa) {
                vmm_napp_unload_locked();
                spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
                return NULL;
            }
            g_napp_frames[i] = pa;
        }
        uintptr_t va = (uintptr_t)(NAPP_VIRT_BASE + i * PAGE_SIZE);
        if (vmm_map_page_locked(va, g_napp_frames[i], PTE_WRITABLE | PTE_NX) != 0) {
            vmm_napp_unload_locked();
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return NULL;
        }
    }
    g_napp_mapped_pages = pages;
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
    return (void *)(uintptr_t)NAPP_VIRT_BASE;
}

int vmm_napp_finish_load(size_t code_bytes, size_t image_size) {
    if (image_size == 0 || image_size > NAPP_MAX_SIZE) return -1;
    if (code_bytes == 0 || (code_bytes & (PAGE_SIZE - 1ULL)) != 0) return -1;
    if (code_bytes > NAPP_MAX_CODE_SIZE || code_bytes > image_size) return -1;

    size_t total_pages = (image_size + PAGE_SIZE - 1ULL) / PAGE_SIZE;
    size_t code_pages  = code_bytes / PAGE_SIZE;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    if (total_pages > g_napp_mapped_pages || code_pages == 0 || code_pages > total_pages) {
        spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
        return -1;
    }

    /* Flip code+rodata pages from RW+NX to R-X (never RWX). */
    for (size_t i = 0; i < code_pages; i++) {
        uintptr_t va = (uintptr_t)(NAPP_VIRT_BASE + i * PAGE_SIZE);
        if (vmm_map_page_locked(va, g_napp_frames[i], 0) != 0) {
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return -1;
        }
    }
    /* Keep remaining data/BSS pages strictly RW+NX. */
    for (size_t i = code_pages; i < total_pages; i++) {
        uintptr_t va = (uintptr_t)(NAPP_VIRT_BASE + i * PAGE_SIZE);
        if (vmm_map_page_locked(va, g_napp_frames[i], PTE_WRITABLE | PTE_NX) != 0) {
            spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);
            return -1;
        }
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);

    /* F.4 / F.5 / S0.4: W^X downgrade (RW+NX -> R-X) must shoot down all online CPUs. */
    if (vmm_tlb_shootdown(NULL, (uintptr_t)NAPP_VIRT_BASE, code_pages, 0) != 0) {
        return -1;
    }

    serial_printf("[VMM] NAPP64 W^X armed: code=%lluB (%llu pages R-X), data=%llu pages RW-\n",
                  (unsigned long long)code_bytes,
                  (unsigned long long)code_pages,
                  (unsigned long long)(total_pages - code_pages));
    log_region_perm("NAPP(code)   ", (uintptr_t)NAPP_VIRT_BASE);
    if (code_pages > 1) {
        log_region_perm("NAPP(codeHi) ", (uintptr_t)(NAPP_VIRT_BASE + (code_pages - 1) * PAGE_SIZE));
    }
    if (total_pages > code_pages) {
        log_region_perm("NAPP(data)   ", (uintptr_t)(NAPP_VIRT_BASE + code_pages * PAGE_SIZE));
    }
    return 0;
}

/* ---------------- Per-Process Address Spaces (VmmAddressSpace) ---------------- */
static void vmm_ensure_kernel_pml4_slot(uintptr_t virt) {
    uint64_t idx4 = ((uint64_t)virt >> 39) & 0x1FFu;
    if (idx4 < 256u) return;
    uint64_t *pml4 = (uint64_t *)phys_to_virt(g_pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) {
        pml4[idx4] = alloc_zero_table() | PTE_PRESENT | PTE_WRITABLE;
    }
}

VmmAddressSpace *vmm_kernel_as(void) {
    return &g_kernel_as;
}

uint64_t vmm_current_cr3(void) {
    uint64_t cr3 = 0;
    __asm__ volatile("movq %%cr3, %0" : "=r"(cr3));
    return cr3 & PTE_ADDR_MASK;
}

static int vmm_as_valid_user(const VmmAddressSpace *as) {
    if (!as || as->is_kernel || !as->pml4_phys) return 0;
    if (as->pml4_phys == g_pml4_phys || g_phys_map_offset == 0) return 0;
    if ((as->pml4_phys & (PAGE_SIZE - 1ULL)) != 0) return 0;
    if ((as->pml4_phys & ~PTE_ADDR_MASK) != 0) return 0;
    return 1;
}

int vmm_as_create(VmmAddressSpace *out_as) {
    if (!out_as) return -1;
    out_as->pml4_phys    = 0;
    out_as->is_kernel    = 0;
    out_as->mapped_pages = 0;
    out_as->active_cpus  = 0ULL;
    spin_lock_init(&out_as->lock, LOCK_RANK_VMM_AS, 0u, "vmm_as");
    if (!g_pml4_phys || g_phys_map_offset == 0) return -1;
    uint64_t pml4_pa = alloc_zero_user_table();
    if (!pml4_pa) return -1;

    uintptr_t irq = spin_lock_irqsave(&g_vmm_kernel_lock);
    uint64_t *dst = (uint64_t *)phys_to_virt(pml4_pa);
    const uint64_t *src = (const uint64_t *)phys_to_virt(g_pml4_phys);
    for (uint64_t i = 256u; i < 512u; i++) {
        dst[i] = src[i];
    }
    spin_unlock_irqrestore(&g_vmm_kernel_lock, irq);

    out_as->pml4_phys    = pml4_pa;
    out_as->is_kernel    = 0;
    out_as->mapped_pages = 0;
    out_as->active_cpus  = 0ULL;
    return 0;
}

int vmm_as_switch(const VmmAddressSpace *as) {
    if (!as || !as->pml4_phys) return -1;
    if ((as->pml4_phys & (PAGE_SIZE - 1ULL)) != 0) return -1;
    if ((as->pml4_phys & ~PTE_ADDR_MASK) != 0) return -1;

    uintptr_t fl = irq_save();
    uint32_t cpu_idx = 0u;
    if (atomic_load_acquire(&g_tlb_ready)) {
        CpuLocal *cpu = this_cpu();
        if (cpu && cpu->self == cpu && cpu->cpu_index < SMP_MAX_CPUS) {
            cpu_idx = cpu->cpu_index;
        }
    }
    /* Publish this CPU in as->active_cpus BEFORE loading CR3 (with IF=0 so no
     * lazy-clear shootdown IPI can race ahead of the movq %cr3 reload). */
    atomic_or_acq_rel(&((VmmAddressSpace *)as)->active_cpus, 1ULL << cpu_idx);
    __asm__ volatile("movq %0, %%cr3" : : "r"(as->pml4_phys) : "memory");
    irq_restore(fl);
    return 0;
}

uint64_t vmm_as_query_pte(const VmmAddressSpace *as, uintptr_t virt) {
    if (!as || !as->pml4_phys || g_phys_map_offset == 0) return 0;
    if ((as->pml4_phys & (PAGE_SIZE - 1ULL)) != 0 || (as->pml4_phys & ~PTE_ADDR_MASK) != 0) return 0;
    SpinLock *lk = as->is_kernel ? &g_vmm_kernel_lock : &((VmmAddressSpace *)as)->lock;
    uintptr_t irq = spin_lock_irqsave(lk);
    uint64_t pte = vmm_query_pte_in(as->pml4_phys, virt);
    spin_unlock_irqrestore(lk, irq);
    return pte;
}

int vmm_as_map_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t phys, uint64_t flags) {
    if (!vmm_as_valid_user(as)) return -1;
    uint64_t v = (uint64_t)virt;
    if (v < USER_VA_MIN || v >= USER_VA_MAX) return -1;
    if ((v & (PAGE_SIZE - 1ULL)) != 0) return -1;
    if (phys == 0 || (phys & (PAGE_SIZE - 1ULL)) != 0 || (phys & ~PTE_ADDR_MASK) != 0) return -1;
    if ((flags & ~VMM_USER_ALLOWED_FLAGS) != 0) return -1;
    /* Strict W^X: reject writable + executable requests instead of silently coercing. */
    if ((flags & PTE_WRITABLE) && !(flags & PTE_NX)) return -1;

    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;
    uint64_t idx1 = (v >> 12) & 0x1FFu;
    if (idx4 >= 256u) return -1;

    uint64_t leaf_flags = (flags & VMM_USER_ALLOWED_FLAGS) | PTE_PRESENT | PTE_USER;
    uint64_t new_pdpt = 0, new_pd = 0, new_pt = 0;

    uintptr_t irq = spin_lock_irqsave(&as->lock);
    uint64_t *pml4 = (uint64_t *)phys_to_virt(as->pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) {
        new_pdpt = alloc_zero_user_table();
        if (!new_pdpt) goto fail;
        pml4[idx4] = new_pdpt | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    }

    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (pdpt[idx3] & PTE_PS) goto fail;
    if (!(pdpt[idx3] & PTE_PRESENT)) {
        new_pd = alloc_zero_user_table();
        if (!new_pd) goto fail;
        pdpt[idx3] = new_pd | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    }

    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    if (pd[idx2] & PTE_PS) goto fail;
    if (!(pd[idx2] & PTE_PRESENT)) {
        new_pt = alloc_zero_user_table();
        if (!new_pt) goto fail;
        pd[idx2] = new_pt | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    }

    uint64_t *pt = (uint64_t *)phys_to_virt(pd[idx2] & PTE_ADDR_MASK);
    if (pt[idx1] & PTE_PRESENT) {
        /* Refuse silent overwrite of an already-mapped page. */
        goto fail;
    }

    pt[idx1] = (phys & PTE_ADDR_MASK) | leaf_flags;
    as->mapped_pages++;
    if (vmm_current_cr3() == as->pml4_phys) invlpg(virt);
    spin_unlock_irqrestore(&as->lock, irq);
    return 0;

fail:
    if (new_pt) {
        uint64_t *pd_rb = (uint64_t *)phys_to_virt(
            ((uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK))[idx3] & PTE_ADDR_MASK);
        pd_rb[idx2] = 0;
        pmm_free_frame(new_pt);
    }
    if (new_pd) {
        uint64_t *pdpt_rb = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
        pdpt_rb[idx3] = 0;
        pmm_free_frame(new_pd);
    }
    if (new_pdpt) {
        pml4[idx4] = 0;
        pmm_free_frame(new_pdpt);
    }
    spin_unlock_irqrestore(&as->lock, irq);
    return -1;
}

int vmm_as_protect_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t new_flags) {
    if (!vmm_as_valid_user(as)) return -1;
    uint64_t v = (uint64_t)virt;
    if (v < USER_VA_MIN || v >= USER_VA_MAX) return -1;
    if ((v & (PAGE_SIZE - 1ULL)) != 0) return -1;
    if ((new_flags & ~VMM_USER_ALLOWED_FLAGS) != 0) return -1;
    /* Strict W^X: reject writable + executable requests. */
    if ((new_flags & PTE_WRITABLE) && !(new_flags & PTE_NX)) return -1;

    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;
    uint64_t idx1 = (v >> 12) & 0x1FFu;
    if (idx4 >= 256u) return -1;

    uintptr_t irq = spin_lock_irqsave(&as->lock);
    uint64_t *pml4 = (uint64_t *)phys_to_virt(as->pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (!(pdpt[idx3] & PTE_PRESENT) || (pdpt[idx3] & PTE_PS)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }
    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    if (!(pd[idx2] & PTE_PRESENT) || (pd[idx2] & PTE_PS)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }
    uint64_t *pt = (uint64_t *)phys_to_virt(pd[idx2] & PTE_ADDR_MASK);
    if (!(pt[idx1] & PTE_PRESENT) || !(pt[idx1] & PTE_USER)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }

    uint64_t old_pte = pt[idx1];
    uint64_t pa      = old_pte & PTE_ADDR_MASK;
    uint64_t owned   = old_pte & PTE_OWNED;
    uint64_t new_pte = pa | (new_flags & VMM_USER_ALLOWED_FLAGS) | owned | PTE_PRESENT | PTE_USER;
    /* F.5: Permission downgrades (RW->RO, X->NX, U->S) require a cross-CPU TLB shootdown;
     * permission upgrades do not. */
    int is_downgrade =
        (((old_pte & PTE_WRITABLE) != 0ULL) && ((new_pte & PTE_WRITABLE) == 0ULL)) ||
        (((old_pte & PTE_NX)       == 0ULL) && ((new_pte & PTE_NX)       != 0ULL)) ||
        (((old_pte & PTE_USER)     != 0ULL) && ((new_pte & PTE_USER)     == 0ULL));
    pt[idx1] = new_pte;
    if (!is_downgrade && vmm_current_cr3() == as->pml4_phys) invlpg(virt);
    spin_unlock_irqrestore(&as->lock, irq);

    if (is_downgrade) {
        if (vmm_tlb_shootdown(as, virt, 1u, 0) != 0) {
            return -1;
        }
    }
    return 0;
}

int vmm_as_unmap_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t *out_phys) {
    if (!vmm_as_valid_user(as)) return -1;
    uint64_t v = (uint64_t)virt;
    if (v < USER_VA_MIN || v >= USER_VA_MAX) return -1;
    if ((v & (PAGE_SIZE - 1ULL)) != 0) return -1;

    uint64_t idx4 = (v >> 39) & 0x1FFu;
    uint64_t idx3 = (v >> 30) & 0x1FFu;
    uint64_t idx2 = (v >> 21) & 0x1FFu;
    uint64_t idx1 = (v >> 12) & 0x1FFu;
    if (idx4 >= 256u) return -1;

    uintptr_t irq = spin_lock_irqsave(&as->lock);
    uint64_t *pml4 = (uint64_t *)phys_to_virt(as->pml4_phys);
    if (!(pml4[idx4] & PTE_PRESENT)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }

    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & PTE_ADDR_MASK);
    if (!(pdpt[idx3] & PTE_PRESENT) || (pdpt[idx3] & PTE_PS)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }

    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[idx3] & PTE_ADDR_MASK);
    if (!(pd[idx2] & PTE_PRESENT) || (pd[idx2] & PTE_PS)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }

    uint64_t *pt = (uint64_t *)phys_to_virt(pd[idx2] & PTE_ADDR_MASK);
    if (!(pt[idx1] & PTE_PRESENT)) { spin_unlock_irqrestore(&as->lock, irq); return -1; }

    uint64_t pa = pt[idx1] & PTE_ADDR_MASK;
    pt[idx1] = 0;
    if (as->mapped_pages > 0) as->mapped_pages--;
    spin_unlock_irqrestore(&as->lock, irq);

    /* F.4 / S0.4: Complete cross-CPU TLB shootdown BEFORE returning pa for PMM
     * free/reuse. If shootdown fails, quarantine pa immediately and hand back 0
     * so callers never free it to the PMM. */
    if (vmm_tlb_shootdown(as, virt, 1u, 0) != 0) {
        pmm_quarantine_frame(pa);
        if (out_phys) *out_phys = 0;
        return 0;
    }

    if (out_phys) *out_phys = pa;
    return 0;
}

int vmm_as_destroy(VmmAddressSpace *as) {
    if (!vmm_as_valid_user(as)) return -1;

    uintptr_t irq = spin_lock_irqsave(&as->lock);
    if (vmm_current_cr3() == as->pml4_phys) {
        spin_unlock_irqrestore(&as->lock, irq);
        return -1;
    }
    uint64_t active = atomic_load_acquire(&as->active_cpus);
    spin_unlock_irqrestore(&as->lock, irq);

    /* F.4 / S0.4: Flush every CPU that ever loaded this AS BEFORE freeing any
     * leaf frames or user PT/PD/PDPT/PML4 page table pages back to the PMM. If
     * shootdown fails, quarantine all owned leaf and page-table frames instead. */
    int sd_ok = 1;
    if (active != 0ULL) {
        sd_ok = (vmm_tlb_shootdown(as, 0, 0, 0) == 0);
    }

    irq = spin_lock_irqsave(&as->lock);
    if (!vmm_as_valid_user(as) || vmm_current_cr3() == as->pml4_phys) {
        spin_unlock_irqrestore(&as->lock, irq);
        return -1;
    }

    uint64_t pml4_pa = as->pml4_phys;
    uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_pa);

    /* Walk strictly the private user half PML4[0..255]; never free shared kernel tables [256..511]. */
    for (uint64_t i4 = 0; i4 < 256u; i4++) {
        if (!(pml4[i4] & PTE_PRESENT)) continue;
        uint64_t pdpt_pa = pml4[i4] & PTE_ADDR_MASK;
        uint64_t *pdpt = (uint64_t *)phys_to_virt(pdpt_pa);

        for (uint64_t i3 = 0; i3 < 512u; i3++) {
            if (!(pdpt[i3] & PTE_PRESENT) || (pdpt[i3] & PTE_PS)) continue;
            uint64_t pd_pa = pdpt[i3] & PTE_ADDR_MASK;
            uint64_t *pd = (uint64_t *)phys_to_virt(pd_pa);

            for (uint64_t i2 = 0; i2 < 512u; i2++) {
                if (!(pd[i2] & PTE_PRESENT) || (pd[i2] & PTE_PS)) continue;
                uint64_t pt_pa = pd[i2] & PTE_ADDR_MASK;
                uint64_t *pt = (uint64_t *)phys_to_virt(pt_pa);

                for (uint64_t i1 = 0; i1 < 512u; i1++) {
                    if (pt[i1] & PTE_PRESENT) {
                        uint64_t leaf_pte = pt[i1];
                        pt[i1] = 0;
                        if (leaf_pte & PTE_OWNED) {
                            uint64_t lpa = leaf_pte & PTE_ADDR_MASK;
                            if (sd_ok) pmm_free_frame(lpa);
                            else       pmm_quarantine_frame(lpa);
                        }
                    }
                }
                pd[i2] = 0;
                if (sd_ok) pmm_free_frame(pt_pa);
                else       pmm_quarantine_frame(pt_pa);
            }
            pdpt[i3] = 0;
            if (sd_ok) pmm_free_frame(pd_pa);
            else       pmm_quarantine_frame(pd_pa);
        }
        pml4[i4] = 0;
        if (sd_ok) pmm_free_frame(pdpt_pa);
        else       pmm_quarantine_frame(pdpt_pa);
    }

    if (sd_ok) {
        memset(pml4, 0, PAGE_SIZE);
    } else {
        /* Preserve shared kernel-half PML4[256..511] in quarantined PML4. */
        memset(pml4, 0, 256u * sizeof(uint64_t));
    }
    as->pml4_phys = 0;
    as->mapped_pages = 0;
    atomic_store_release(&as->active_cpus, 0ULL);
    if (sd_ok) pmm_free_frame(pml4_pa);
    else       pmm_quarantine_frame(pml4_pa);
    spin_unlock_irqrestore(&as->lock, irq);
    return 0;
}

void vmm_print_region_summary(void) {
    uintptr_t txt_va  = (uintptr_t)_text_start;
    uintptr_t ro_va   = (uintptr_t)_rodata_start;
    uintptr_t rw_va   = (uintptr_t)_rodata_end;
    uint64_t  txt_pa  = kernel_va_to_pa(txt_va);
    uint64_t  ro_pa   = kernel_va_to_pa(ro_va);

    serial_printf("[VMM] Final page mapping permissions (from hardware PTEs):\n");
    log_region_perm(".text        ", txt_va);
    log_region_perm(".rodata      ", ro_va);
    log_region_perm(".data+.bss   ", rw_va);
    if (g_guard_saved_count > 0) log_region_perm("guard(kstack)", g_guard_saved[0]);
    if (g_guard_saved_count > 1) log_region_perm("guard(IST1)  ", g_guard_saved[1]);
    if (g_guard_saved_count > 2) log_region_perm("guard(IST2)  ", g_guard_saved[2]);
    if (g_guard_saved_count > 3) log_region_perm("guard(IST3)  ", g_guard_saved[3]);
    if (g_guard_saved_count > 4) log_region_perm("guard(IST4)  ", g_guard_saved[4]);
    log_region_perm("HHDM(ktext)  ", (uintptr_t)(HHDM_VIRT_BASE + txt_pa));
    log_region_perm("HHDM(krodata)", (uintptr_t)(HHDM_VIRT_BASE + ro_pa));
    log_region_perm("HHDM(RAM)    ", (uintptr_t)(HHDM_VIRT_BASE + g_pmm_bmp_phys));
    if (g_hhdm_mapped_size > PMM_BOOT_IDENT_LIMIT) {
        log_region_perm("HHDM(>4GiB)  ", (uintptr_t)(HHDM_VIRT_BASE + PMM_BOOT_IDENT_LIMIT));
    }
    log_region_perm("HHDM(LAPIC)  ", (uintptr_t)(HHDM_VIRT_BASE + 0xFEE00000ULL));
    if (g_lfb_virt_saved) {
        log_region_perm("LFB(MMIO)    ", g_lfb_virt_saved);
    }
    log_region_perm("KHEAP        ", (uintptr_t)KHEAP_VIRT_BASE);
    log_region_perm("PML4[0]      ", (uintptr_t)0);
}

/* Build sorted, non-overlapping HHDM spans covering ONLY usable RAM (type 1),
 * ACPI reclaimable (type 3), and ACPI NVS (type 4), excluding whole pages
 * marked Reserved (type 2) or Bad RAM (type 5) and all unlisted MMIO holes. */
static void vmm_build_hhdm_spans(void) {
    static PhysSpan raw[MM_MAX_REGIONS];
    uint32_t n_raw = 0;

    for (uint32_t i = 0; i < g_mm_region_count; i++) {
        uint32_t ty = g_mm_regions[i].type;
        if (ty != 1u && ty != 3u && ty != 4u) continue;
        if (g_mm_regions[i].len == 0) continue;
        uint64_t rs = g_mm_regions[i].addr;
        uint64_t re = rs + g_mm_regions[i].len;
        if (re < rs) re = ~0ULL;
        if (rs >= PMM_MAX_SUPPORTED_PHYS) continue;
        if (re > PMM_MAX_SUPPORTED_PHYS) re = PMM_MAX_SUPPORTED_PHYS;
        uint64_t ps = rs & PAGE_MASK;
        uint64_t pe = (re + PAGE_SIZE - 1ULL) & PAGE_MASK;
        if (pe > PMM_MAX_SUPPORTED_PHYS) pe = PMM_MAX_SUPPORTED_PHYS;
        if (pe <= ps) continue;
        if (n_raw < MM_MAX_REGIONS) {
            raw[n_raw].start = ps;
            raw[n_raw].end   = pe;
            n_raw++;
        }
    }

    /* Sort by start address and merge overlapping/adjacent RAM/ACPI spans. */
    for (uint32_t i = 1; i < n_raw; i++) {
        PhysSpan cur = raw[i];
        uint32_t j = i;
        while (j > 0 && raw[j - 1].start > cur.start) {
            raw[j] = raw[j - 1];
            j--;
        }
        raw[j] = cur;
    }

    g_hhdm_span_count = 0;
    for (uint32_t i = 0; i < n_raw; i++) {
        if (g_hhdm_span_count > 0 && raw[i].start <= g_hhdm_spans[g_hhdm_span_count - 1].end) {
            if (raw[i].end > g_hhdm_spans[g_hhdm_span_count - 1].end) {
                g_hhdm_spans[g_hhdm_span_count - 1].end = raw[i].end;
            }
        } else {
            g_hhdm_spans[g_hhdm_span_count++] = raw[i];
        }
    }

    /* Carve out whole 4 KiB pages explicitly marked Reserved (type 2) or Bad RAM (type 5). */
    for (uint32_t r = 0; r < g_mm_region_count; r++) {
        uint32_t ty = g_mm_regions[r].type;
        if ((ty != 2u && ty != 5u) || g_mm_regions[r].len == 0) continue;
        uint64_t rs = g_mm_regions[r].addr;
        uint64_t re = rs + g_mm_regions[r].len;
        if (re < rs) re = ~0ULL;
        if (rs >= PMM_MAX_SUPPORTED_PHYS) continue;
        if (re > PMM_MAX_SUPPORTED_PHYS) re = PMM_MAX_SUPPORTED_PHYS;
        uint64_t cs = (rs + PAGE_SIZE - 1ULL) & PAGE_MASK;
        uint64_t ce = re & PAGE_MASK;
        if (ce <= cs) continue;

        uint32_t i = 0;
        while (i < g_hhdm_span_count) {
            uint64_t s = g_hhdm_spans[i].start;
            uint64_t e = g_hhdm_spans[i].end;
            if (ce <= s || cs >= e) {
                i++;
                continue;
            }
            if (cs <= s && ce >= e) {
                /* Entire span covered by reserved range: remove it. */
                for (uint32_t k = i + 1; k < g_hhdm_span_count; k++) {
                    g_hhdm_spans[k - 1] = g_hhdm_spans[k];
                }
                g_hhdm_span_count--;
            } else if (cs <= s) {
                g_hhdm_spans[i].start = ce;
                i++;
            } else if (ce >= e) {
                g_hhdm_spans[i].end = cs;
                i++;
            } else {
                /* Split span [s, e) into [s, cs) and [ce, e). */
                if (g_hhdm_span_count < (MM_MAX_REGIONS * 2)) {
                    for (uint32_t k = g_hhdm_span_count; k > i + 1; k--) {
                        g_hhdm_spans[k] = g_hhdm_spans[k - 1];
                    }
                    g_hhdm_spans[i].end       = cs;
                    g_hhdm_spans[i + 1].start = ce;
                    g_hhdm_spans[i + 1].end   = e;
                    g_hhdm_span_count++;
                    i += 2;
                } else {
                    g_hhdm_spans[i].end = cs;
                    i++;
                }
            }
        }
    }
}

void vmm_init(uint64_t lfb_phys, uint64_t lfb_size,
              const uintptr_t *guard_pages, size_t guard_count,
              uintptr_t *out_lfb_virt) {
    g_phys_map_offset = 0; /* identity map from boot.S is active */
    memset(g_mmio_bmp, 0, sizeof(g_mmio_bmp));
    spin_lock_init(&g_mmio_lock, LOCK_RANK_MMIO, 0u, "mmio");

    /* Program IA32_PAT explicitly before building MMIO WC/UC mappings and switching CR3. */
    vmm_program_pat();

    g_pml4_phys = alloc_zero_table();

    g_guard_saved_count = guard_count < 8 ? guard_count : 8;
    for (size_t i = 0; i < g_guard_saved_count; i++) {
        g_guard_saved[i] = guard_pages[i] & PAGE_MASK;
    }

    uintptr_t kva_start = (uintptr_t)_kernel_vma_start & PAGE_MASK;
    uintptr_t kva_end   = ((uintptr_t)_kernel_vma_end + PAGE_SIZE - 1ULL) & PAGE_MASK;
    uintptr_t txt_start = (uintptr_t)_text_start;
    uintptr_t txt_end   = (uintptr_t)_text_end;
    uintptr_t ro_start  = (uintptr_t)_rodata_start;
    uintptr_t ro_end    = (uintptr_t)_rodata_end;

    uint64_t txt_phys_start = kernel_va_to_pa(txt_start);
    uint64_t txt_phys_end   = kernel_va_to_pa(txt_end);
    uint64_t ro_phys_start  = kernel_va_to_pa(ro_start);
    uint64_t ro_phys_end    = kernel_va_to_pa(ro_end);

    /* 1. Direct Physical Map (HHDM) at 0xFFFF880000000000 covering ONLY usable RAM,
     *    ACPI reclaimable, and ACPI NVS spans (non-RAM MMIO holes remain unmapped!).
     *    Aligned 2 MiB interior chunks use 2 MiB WB+NX pages; edges and kernel
     *    .text/.rodata frames use 4 KiB pages with kernel code/rodata mapped R--. */
    vmm_build_hhdm_spans();
    g_hhdm_mapped_size  = 0;
    g_hhdm_mapped_bytes = 0;

    for (uint32_t i = 0; i < g_hhdm_span_count; i++) {
        uint64_t s = g_hhdm_spans[i].start;
        uint64_t e = g_hhdm_spans[i].end;
        if (e > g_hhdm_mapped_size) g_hhdm_mapped_size = e;
        g_hhdm_mapped_bytes += (e - s);

        uint64_t p = s;
        while (p < e) {
            int aligned_2m = ((p & 0x1FFFFFULL) == 0ULL) && ((e - p) >= 0x200000ULL);
            int overlaps_ro = aligned_2m &&
                              ((p < txt_phys_end && p + 0x200000ULL > txt_phys_start) ||
                               (p < ro_phys_end  && p + 0x200000ULL > ro_phys_start));
            if (aligned_2m && !overlaps_ro) {
                vmm_map_2m((uintptr_t)(HHDM_VIRT_BASE + p), p, PTE_WRITABLE | PTE_NX);
                p += 0x200000ULL;
            } else {
                int is_kcode_or_ro = (p >= txt_phys_start && p < txt_phys_end) ||
                                     (p >= ro_phys_start  && p < ro_phys_end);
                uint64_t flags = is_kcode_or_ro ? PTE_NX : (PTE_WRITABLE | PTE_NX);
                vmm_map_page((uintptr_t)(HHDM_VIRT_BASE + p), p, flags);
                p += PAGE_SIZE;
            }
        }
    }

    /* 2. Higher-Half Kernel Image mapped at 4 KiB granularity with strict W^X:
     *    .text = RX, .rodata = R+NX, .data/.bss = RW+NX, guard pages = unmapped. */
    size_t unmapped_guards = 0;
    for (uintptr_t va = kva_start; va < kva_end; va += PAGE_SIZE) {
        if (is_guard_page(va, guard_pages, guard_count)) {
            unmapped_guards++;
            continue;
        }
        uint64_t pa = kernel_va_to_pa(va);
        uint64_t flags;
        if (va >= txt_start && va < txt_end) {
            flags = 0;                       /* .text: R-X (P=1, W=0, NX=0) */
        } else if (va >= ro_start && va < ro_end) {
            flags = PTE_NX;                  /* .rodata: R-- (P=1, W=0, NX=1) */
        } else {
            flags = PTE_WRITABLE | PTE_NX;   /* .data/.bss: RW- (P=1, W=1, NX=1) */
        }
        vmm_map_page(va, pa, flags);
    }

    /* 3. Linear Framebuffer mapped Write-Combining (PAT WC) through vmm_map_mmio(). */
    uintptr_t lfb_virt = 0;
    if (lfb_phys != 0 && lfb_size > 0) {
        void *mapped = vmm_map_mmio(lfb_phys, (size_t)lfb_size, VMM_CACHE_WC);
        if (!mapped) {
            serial_printf("[VMM] FATAL: vmm_map_mmio failed for LFB phys=0x%llX size=%llu\n",
                          (unsigned long long)lfb_phys, (unsigned long long)lfb_size);
            for (;;) { cli(); hlt(); }
        }
        lfb_virt = (uintptr_t)mapped;
    }
    g_lfb_virt_saved = lfb_virt;

    /* 4. Pre-map initial 8 MiB paged kernel heap at KHEAP_VIRT_BASE (RW+NX). */
    g_heap_mapped = 0;
    size_t init_heap = vmm_heap_grow(8u * 1024u * 1024u);

    /* 5. Pre-allocate top-level PDPTs for all kernel dynamic PML4 slots so that
     *    copying kernel PML4[256..511] into per-process address spaces automatically
     *    shares all future heap growth, thread stacks, MMIO/LFB, and NAPP64 mappings. */
    vmm_ensure_kernel_pml4_slot((uintptr_t)HHDM_VIRT_BASE);
    vmm_ensure_kernel_pml4_slot((uintptr_t)MMIO_VIRT_BASE);
    vmm_ensure_kernel_pml4_slot((uintptr_t)KSTACK_VIRT_BASE);
    vmm_ensure_kernel_pml4_slot((uintptr_t)KHEAP_VIRT_BASE);
    vmm_ensure_kernel_pml4_slot((uintptr_t)NAPP_VIRT_BASE);
    vmm_ensure_kernel_pml4_slot((uintptr_t)KERNEL_VMA_BASE);

    g_kernel_as.pml4_phys = g_pml4_phys;
    g_kernel_as.is_kernel = 1;
    g_kernel_as.active_cpus = 1ULL;
    spin_lock_init(&g_kernel_as.lock, LOCK_RANK_VMM_AS, 0u, "kernel_as");

    /* Reserve at least 32 MiB (8192 frames) or 25% of free RAM strictly for kernel use. */
    uint64_t avail_frames = pmm_free_frames();
    uint64_t kernel_reserve = avail_frames / 4ULL;
    if (kernel_reserve < 8192ULL) kernel_reserve = 8192ULL;
    g_user_global_pages = 0;
    g_user_global_max_pages = (avail_frames > kernel_reserve) ? (avail_frames - kernel_reserve) : 0ULL;

    /* 6. Activate our 4-level page table (PML4[0] is now UNMAPPED!). */
    __asm__ volatile("movq %0, %%cr3" : : "r"(g_pml4_phys) : "memory");
    g_phys_map_offset = HHDM_VIRT_BASE;

    if (out_lfb_virt) *out_lfb_virt = lfb_virt;

    serial_printf("[VMM] 4-level paging + W^X active (CR3=0x%llX, PML4[0] unmapped, %llu guard pages unmapped).\n",
                  (unsigned long long)g_pml4_phys, (unsigned long long)unmapped_guards);
    serial_printf("[VMM] HHDM=%p (%u RAM/ACPI spans, %llu MB mapped, top=0x%llX, MMIO holes unmapped) LFB=%p KHEAP=%p (%u KB mapped).\n",
                  (void *)(uintptr_t)HHDM_VIRT_BASE,
                  (unsigned)g_hhdm_span_count,
                  (unsigned long long)(g_hhdm_mapped_bytes / (1024ULL * 1024ULL)),
                  (unsigned long long)g_hhdm_mapped_size,
                  (void *)lfb_virt,
                  (void *)(uintptr_t)KHEAP_VIRT_BASE,
                  (unsigned)(init_heap / 1024u));
    vmm_print_region_summary();
}
