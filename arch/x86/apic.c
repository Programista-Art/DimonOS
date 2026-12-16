#include "apic.h"
#include "mm.h"
#include "io.h"
#include <stdint.h>
#include <stddef.h>

void serial_printf(const char *fmt, ...);

#define MSR_IA32_APIC_BASE    0x0000001Bu
#define APIC_BASE_BSP         (1ULL << 8)
#define APIC_BASE_X2APIC      (1ULL << 10)
#define APIC_BASE_GLOBAL_EN   (1ULL << 11)

#define LAPIC_SVR_ENABLE      (1u << 8)
#define LAPIC_LVT_MASKED      (1u << 16)
#define LAPIC_LVT_PERIODIC    (1u << 17)
#define LAPIC_LVT_NMI         (4u << 8)
#define LAPIC_LVT_EXTINT      (7u << 8)
#define LAPIC_LVT_POL_LOW     (1u << 13)
#define LAPIC_LVT_TRIG_LEVEL  (1u << 15)

#define IOAPIC_REG_ID         0x00u
#define IOAPIC_REG_VER        0x01u
#define IOAPIC_REG_REDIR_BASE 0x10u
#define IOAPIC_REDIR_MASKED   (1u << 16)
#define IOAPIC_REDIR_POL_LOW  (1u << 13)
#define IOAPIC_REDIR_LEVEL    (1u << 15)

#define HPET_REG_GCAP_ID      0x00u
#define HPET_REG_GCFG         0x10u
#define HPET_REG_MAIN_CNT     0xF0u

typedef struct {
    volatile uint32_t *mmio;
    uint32_t           phys;
    uint32_t           gsi_base;
    uint32_t           max_redir;
    uint8_t            id;
} IoapicDev;

static int                g_apic_active       = 0;
static int                g_lapic_x2apic      = 0;
static volatile uint32_t *g_lapic_mmio        = NULL;
static uint32_t           g_bsp_lapic_id      = 0;
static IoapicDev          g_ioapics[ACPI_MAX_IOAPICS];
static uint32_t           g_ioapic_count      = 0;
static uint32_t           g_lapic_ticks_ms    = 0;
static const char        *g_calib_source      = "NONE";
static volatile uint8_t  *g_hpet_mmio         = NULL;
static uint64_t           g_hpet_mapped_phys  = 0;
static uint32_t           g_hpet_period_fs    = 0;
static int                g_hpet_is_64bit     = 0;
static int                g_hpet_ready        = 0;
static uint64_t           g_tsc_per_10ms      = 0;

static inline uint64_t apic_rdtsc_serialized(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}
#ifdef DIMON_SELFTEST
static int                g_apic_fault_inject = APIC_FAULT_NONE;
void apic_set_fault_inject(int mode) { g_apic_fault_inject = mode; }
#endif

static inline uint64_t apic_rdmsr(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void apic_wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

uint32_t apic_x2apic_msr_for_reg(uint32_t reg_offset) {
    return 0x800u + (reg_offset >> 4);
}

static uint32_t lapic_read(uint32_t reg) {
    if (g_lapic_x2apic) {
        return (uint32_t)apic_rdmsr(apic_x2apic_msr_for_reg(reg));
    }
    if (!g_lapic_mmio) return 0;
    return g_lapic_mmio[reg >> 2];
}

static void lapic_write(uint32_t reg, uint32_t val) {
    if (g_lapic_x2apic) {
        apic_wrmsr(apic_x2apic_msr_for_reg(reg), (uint64_t)val);
        return;
    }
    if (!g_lapic_mmio) return;
    g_lapic_mmio[reg >> 2] = val;
    /* Read back ID register to flush posted MMIO write on xAPIC. */
    (void)g_lapic_mmio[LAPIC_REG_ID >> 2];
}

uint32_t lapic_id(void) {
    uint32_t raw = lapic_read(LAPIC_REG_ID);
    return g_lapic_x2apic ? raw : ((raw >> 24) & 0xFFu);
}

void lapic_eoi(void) {
    if (!g_apic_active) return;
    if (g_lapic_x2apic) {
        apic_wrmsr(apic_x2apic_msr_for_reg(LAPIC_REG_EOI), 0ULL);
    } else if (g_lapic_mmio) {
        g_lapic_mmio[LAPIC_REG_EOI >> 2] = 0u;
    }
}

static uint32_t ioapic_read(const IoapicDev *io, uint32_t reg) {
    io->mmio[0] = reg;          /* IOREGSEL @ +0x00 */
    return io->mmio[4];         /* IOWIN    @ +0x10 */
}

static void ioapic_write(const IoapicDev *io, uint32_t reg, uint32_t val) {
    io->mmio[0] = reg;          /* IOREGSEL @ +0x00 */
    io->mmio[4] = val;          /* IOWIN    @ +0x10 */
}

static void ioapic_write_redir(const IoapicDev *io, uint32_t pin, uint32_t lo, uint32_t hi) {
    uint32_t reg = IOAPIC_REG_REDIR_BASE + pin * 2u;
    /* Mask first, write destination high dword, then write final low dword. */
    ioapic_write(io, reg, lo | IOAPIC_REDIR_MASKED);
    ioapic_write(io, reg + 1u, hi);
    ioapic_write(io, reg, lo);
}

int apic_validate_ioapic_dest(uint32_t dest_apic_id) {
    /* Legacy IOAPIC redirection entry physical destination field is 8 bits (0..255).
     * Without interrupt remapping, any APIC ID > 255 cannot be targeted safely. */
    return (dest_apic_id <= 255u) ? 0 : -1;
}

int apic_validate_ioapic_ranges(const uint32_t *gsi_bases, const uint32_t *pins, uint32_t count) {
    if (!gsi_bases || !pins || count == 0u) return -1;
    for (uint32_t i = 0; i < count; i++) {
        if (pins[i] == 0u || pins[i] > 240u) return -1;
        uint64_t s_i = (uint64_t)gsi_bases[i];
        uint64_t e_i = s_i + (uint64_t)pins[i];
        if (e_i > 0xFFFFFFFFULL) return -1;
        for (uint32_t j = 0; j < i; j++) {
            uint64_t s_j = (uint64_t)gsi_bases[j];
            uint64_t e_j = s_j + (uint64_t)pins[j];
            if (s_i < e_j && e_i > s_j) {
                return -1;
            }
        }
    }
    return 0;
}

static int ioapic_route_isa_irq(const AcpiInfo *acpi, uint8_t isa_irq,
                                uint8_t vector, uint32_t dest_apic_id,
                                uint32_t *out_gsi, uint16_t *out_flags) {
    if (apic_validate_ioapic_dest(dest_apic_id) != 0) {
        serial_printf("[APIC] Cannot route ISA IRQ %u via IOAPIC: dest APIC ID %u > 255 (no interrupt remapping).\n",
                      (unsigned)isa_irq, (unsigned)dest_apic_id);
        return -1;
    }

    uint32_t gsi   = (uint32_t)isa_irq;
    uint16_t flags = 0u; /* Default ISA: edge-triggered, active-high */

    for (uint32_t i = 0; i < acpi->iso_count; i++) {
        if (acpi->isos[i].bus == 0u && acpi->isos[i].source == isa_irq) {
            gsi   = acpi->isos[i].gsi;
            flags = acpi->isos[i].flags;
            break;
        }
    }

    const IoapicDev *target = NULL;
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        if (gsi >= g_ioapics[i].gsi_base &&
            gsi < g_ioapics[i].gsi_base + g_ioapics[i].max_redir) {
            target = &g_ioapics[i];
            break;
        }
    }
    if (!target) return -1;

    uint32_t pin = gsi - target->gsi_base;
    uint32_t lo  = (uint32_t)vector; /* Fixed delivery mode (000), physical dest (0), unmasked */
    uint16_t pol  = flags & 0x3u;
    uint16_t trig = (flags >> 2) & 0x3u;
    if (pol == 3u)  lo |= IOAPIC_REDIR_POL_LOW;
    if (trig == 3u) lo |= IOAPIC_REDIR_LEVEL;

    uint32_t hi = (dest_apic_id & 0xFFu) << 24;
    ioapic_write_redir(target, pin, lo, hi);

    if (out_gsi)   *out_gsi   = gsi;
    if (out_flags) *out_flags = flags;
    return 0;
}

/* S0.3: Map HPET once and keep the mapping for timer calibration and calibrated delays. */
static int hpet_ensure_ready(const AcpiInfo *acpi) {
    if (g_hpet_ready && g_hpet_mmio) return 1;
    if (!acpi || !acpi->has_hpet || acpi->hpet_phys == 0ULL) return 0;

    if (!g_hpet_mmio || g_hpet_mapped_phys != acpi->hpet_phys) {
        if (g_hpet_mmio) {
            (void)vmm_unmap_mmio((void *)(uintptr_t)g_hpet_mmio, PAGE_SIZE);
            g_hpet_mmio = NULL;
            g_hpet_mapped_phys = 0;
        }
        void *mm = vmm_map_mmio(acpi->hpet_phys, PAGE_SIZE, VMM_CACHE_UC);
        if (!mm) return 0;
        g_hpet_mmio        = (volatile uint8_t *)mm;
        g_hpet_mapped_phys = acpi->hpet_phys;
    }

    uint64_t gcap = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_GCAP_ID);
    uint32_t period_fs = (uint32_t)(gcap >> 32);
    /* IA-PC HPET spec §2.3.4: counter period must be non-zero and <= 10^8 fs (100 ns). */
    if (period_fs == 0u || period_fs > 100000000u) {
        (void)vmm_unmap_mmio((void *)(uintptr_t)g_hpet_mmio, PAGE_SIZE);
        g_hpet_mmio = NULL;
        g_hpet_mapped_phys = 0;
        return 0;
    }
    g_hpet_period_fs = period_fs;
    g_hpet_is_64bit  = ((gcap & (1ULL << 13)) != 0ULL) ? 1 : 0;

    /* Enable HPET main counter and keep legacy replacement routing disabled. */
    uint64_t gcfg = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_GCFG);
    gcfg |= 1ULL;        /* ENABLE_CNF */
    gcfg &= ~(1ULL << 1);/* LEG_RT_CNF = 0 */
    *(volatile uint64_t *)(g_hpet_mmio + HPET_REG_GCFG) = gcfg;

    /* Verify main counter actually increments. */
    uint64_t c0 = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
    int moving = 0;
    for (uint32_t spin = 0; spin < 2000000u; spin++) {
        uint64_t c1 = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
        if (c1 != c0) {
            moving = 1;
            break;
        }
        __asm__ volatile("pause");
    }
    if (!moving) {
        (void)vmm_unmap_mmio((void *)(uintptr_t)g_hpet_mmio, PAGE_SIZE);
        g_hpet_mmio = NULL;
        g_hpet_mapped_phys = 0;
        return 0;
    }

    g_hpet_ready = 1;
    return 1;
}

static uint32_t calibrate_lapic_via_hpet(const AcpiInfo *acpi) {
    if (!hpet_ensure_ready(acpi)) return 0u;

    /* 10 ms = 10^13 femtoseconds. */
    const uint64_t fs_10ms = 10000000000000ULL;
    uint64_t target_ticks = fs_10ms / (uint64_t)g_hpet_period_fs;
    if (target_ticks == 0ULL) return 0u;

    lapic_write(LAPIC_REG_TMR_DCR, 0x3u); /* Divide by 16 */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);

    uint64_t t_start = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
    uint64_t tsc_start = apic_rdtsc_serialized();
    lapic_write(LAPIC_REG_TMR_ICR, 0xFFFFFFFFu);

    uint64_t elapsed_hpet = 0;
    for (uint64_t guard = 0; guard < 200000000ULL; guard++) {
        uint64_t t_now = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
        elapsed_hpet = g_hpet_is_64bit
                       ? (t_now - t_start)
                       : (uint64_t)(uint32_t)((uint32_t)t_now - (uint32_t)t_start);
        if (elapsed_hpet >= target_ticks) break;
        __asm__ volatile("pause");
    }

    uint64_t tsc_end = apic_rdtsc_serialized();
    uint32_t ccr = lapic_read(LAPIC_REG_TMR_CCR);
    lapic_write(LAPIC_REG_TMR_ICR, 0u);

    if (elapsed_hpet < target_ticks || ccr == 0u || ccr >= 0xFFFFFFFFu) return 0u;
    if (tsc_end > tsc_start) {
        g_tsc_per_10ms = tsc_end - tsc_start;
    }
    uint32_t lapic_elapsed = 0xFFFFFFFFu - ccr;
    return lapic_elapsed / 10u;
}

static uint32_t calibrate_lapic_via_pit_ch2(void) {
    /* 10 ms window on PIT Channel 2 (1,193,182 Hz -> 11,932 ticks), speaker data muted. */
    const uint16_t pit_10ms = 11932u;

    uint8_t gate = inb(0x61);
    /* Clear speaker data (bit 1) and hold gate (bit 0) low while programming mode 0. */
    outb(0x61, (uint8_t)(gate & 0xFCu));
    outb(0x43, 0xB0u); /* Channel 2, lo/hi byte, mode 0 (interrupt on terminal count) */
    outb(0x42, (uint8_t)(pit_10ms & 0xFFu));
    outb(0x42, (uint8_t)((pit_10ms >> 8) & 0xFFu));

    lapic_write(LAPIC_REG_TMR_DCR, 0x3u); /* Divide by 16 */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);

    /* Rising edge on gate (bit 0) starts PIT channel 2 countdown. */
    outb(0x61, (uint8_t)((gate & 0xFCu) | 0x01u));
    uint64_t tsc_start = apic_rdtsc_serialized();
    lapic_write(LAPIC_REG_TMR_ICR, 0xFFFFFFFFu);

    int done = 0;
    for (uint64_t guard = 0; guard < 200000000ULL; guard++) {
        if ((inb(0x61) & 0x20u) != 0u) { /* OUT2 went high */
            done = 1;
            break;
        }
        __asm__ volatile("pause");
    }

    uint64_t tsc_end = apic_rdtsc_serialized();
    uint32_t ccr = lapic_read(LAPIC_REG_TMR_CCR);
    lapic_write(LAPIC_REG_TMR_ICR, 0u);
    outb(0x61, (uint8_t)(gate & 0xFCu)); /* Keep speaker muted */

    if (!done || ccr == 0u || ccr >= 0xFFFFFFFFu) return 0u;
    if (tsc_end > tsc_start) {
        g_tsc_per_10ms = tsc_end - tsc_start;
    }
    uint32_t lapic_elapsed = 0xFFFFFFFFu - ccr;
    return lapic_elapsed / 10u;
}

/* S0.1: Clean abort restoring LAPIC Virtual Wire Mode so 8259 PIC IRQs reach
 * the CPU via LINT0 (ExtINT) after pic_unmask_legacy() and pit_init(). */
static void apic_abort_init(const AcpiInfo *acpi, uint32_t bsp_acpi_uid) {
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        for (uint32_t pin = 0; pin < g_ioapics[i].max_redir; pin++) {
            ioapic_write_redir(&g_ioapics[i], pin, IOAPIC_REDIR_MASKED | (0x20u + (pin & 0x7Fu)), 0u);
        }
        if (g_ioapics[i].mmio) {
            (void)vmm_unmap_mmio((void *)(uintptr_t)g_ioapics[i].mmio, PAGE_SIZE);
            g_ioapics[i].mmio = NULL;
        }
    }
    g_ioapic_count = 0;

    if (g_lapic_x2apic || g_lapic_mmio) {
        uint32_t ver     = lapic_read(LAPIC_REG_VER);
        uint32_t max_lvt = (ver >> 16) & 0xFFu;
        /* Keep SVR software-enabled (bit 8 = 1) so LINT0 ExtINT is NOT forced masked! */
        lapic_write(LAPIC_REG_TPR, 0u);
        lapic_write(LAPIC_REG_SVR, LAPIC_SVR_ENABLE | APIC_VEC_SPURIOUS);
        lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);
        lapic_write(LAPIC_REG_TMR_ICR, 0u);
        if (max_lvt >= 3u) lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
        if (max_lvt >= 4u) lapic_write(LAPIC_REG_LVT_PERF,  LAPIC_LVT_MASKED);
        if (max_lvt >= 5u) lapic_write(LAPIC_REG_LVT_THERM, LAPIC_LVT_MASKED);

        /* Restore Virtual Wire Mode: LINT0 = ExtINT (unmasked, edge, active-high). */
        lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_EXTINT);

        /* LINT1 = NMI (use MADT polarity/trigger flags for BSP if present). */
        uint32_t lint1_lvt = LAPIC_LVT_NMI;
        if (acpi) {
            for (uint32_t i = 0; i < acpi->nmi_count; i++) {
                const AcpiLapicNmiEntry *n = &acpi->nmis[i];
                if (n->lint != 1u) continue;
                int match = (n->is_x2apic && n->acpi_uid == 0xFFFFFFFFu) ||
                            (!n->is_x2apic && n->acpi_uid == 0xFFu) ||
                            (n->acpi_uid == bsp_acpi_uid);
                if (!match) continue;
                lint1_lvt = LAPIC_LVT_NMI;
                if ((n->flags & 0x3u) == 3u)        lint1_lvt |= LAPIC_LVT_POL_LOW;
                if (((n->flags >> 2) & 0x3u) == 3u) lint1_lvt |= LAPIC_LVT_TRIG_LEVEL;
                break;
            }
        }
        lapic_write(LAPIC_REG_LVT_LINT1, lint1_lvt);

        if (g_lapic_mmio) {
            (void)vmm_unmap_mmio((void *)(uintptr_t)g_lapic_mmio, PAGE_SIZE);
            g_lapic_mmio = NULL;
        }
        serial_printf("[APIC] Restored LAPIC virtual wire mode (SVR=0x%X, LINT0=ExtINT, LINT1=NMI) for 8259 PIC fallback.\n",
                      (unsigned)(LAPIC_SVR_ENABLE | APIC_VEC_SPURIOUS));
    }

    g_apic_active    = 0;
    g_lapic_ticks_ms = 0;
    g_calib_source   = "NONE";
}

int apic_init(const AcpiInfo *acpi) {
    g_apic_active    = 0;
    g_lapic_x2apic   = 0;
    g_lapic_mmio     = NULL;
    g_ioapic_count   = 0;
    g_lapic_ticks_ms = 0;
    g_calib_source   = "NONE";

    if (!acpi || !acpi->valid || !acpi->has_madt || acpi->ioapic_count == 0u) {
        return -1;
    }

    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    int has_apic   = (d1 & (1u << 9)) != 0u;
    int has_x2apic = (c1 & (1u << 21)) != 0u;
    if (!has_apic) {
        serial_printf("[APIC] CPU lacks Local APIC (CPUID.01H:EDX[9]=0); using 8259 PIC fallback.\n");
        return -1;
    }

    /* S0.6: Handle firmware handover with x2APIC already enabled (IA32_APIC_BASE[10]=1):
     * never attempt to return to xAPIC mode once x2APIC is active. */
    uint64_t apic_base = apic_rdmsr(MSR_IA32_APIC_BASE);
    int pre_x2apic = (apic_base & APIC_BASE_X2APIC) != 0ULL;
    if (!(apic_base & APIC_BASE_GLOBAL_EN)) {
        apic_base |= APIC_BASE_GLOBAL_EN;
        apic_wrmsr(MSR_IA32_APIC_BASE, apic_base);
    }

    if (pre_x2apic || has_x2apic) {
        if (!pre_x2apic) {
            apic_base |= (APIC_BASE_GLOBAL_EN | APIC_BASE_X2APIC);
            apic_wrmsr(MSR_IA32_APIC_BASE, apic_base);
        }
        g_lapic_x2apic = 1;
    } else {
        void *mapped = vmm_map_mmio(acpi->lapic_phys, PAGE_SIZE, VMM_CACHE_UC);
        if (!mapped) {
            serial_printf("[APIC] Failed to map LAPIC MMIO at 0x%llX; using 8259 PIC fallback.\n",
                          (unsigned long long)acpi->lapic_phys);
            return -1;
        }
        g_lapic_mmio   = (volatile uint32_t *)mapped;
        g_lapic_x2apic = 0;
    }

    g_bsp_lapic_id = lapic_id();

    /* Find BSP ACPI UID from MADT processor entries (default 0 if unmatched). */
    uint32_t bsp_acpi_uid = 0u;
    for (uint32_t i = 0; i < acpi->cpu_count; i++) {
        if (acpi->cpus[i].apic_id == g_bsp_lapic_id) {
            bsp_acpi_uid = acpi->cpus[i].acpi_uid;
            break;
        }
    }

    /* S0.5: Reject BSP APIC ID > 255 before modifying external routing (no interrupt remapping). */
    if (apic_validate_ioapic_dest(g_bsp_lapic_id) != 0) {
        serial_printf("[APIC] BSP APIC ID %u exceeds 8-bit IOAPIC destination width (no interrupt remapping); falling back to 8259 PIC.\n",
                      (unsigned)g_bsp_lapic_id);
        apic_abort_init(acpi, bsp_acpi_uid);
        return -1;
    }

    /* Configure LAPIC: Spurious vector 0xFF + SW enable, TPR=0, mask LVTs except MADT NMIs. */
    lapic_write(LAPIC_REG_TPR, 0u);
    lapic_write(LAPIC_REG_SVR, LAPIC_SVR_ENABLE | APIC_VEC_SPURIOUS);
    lapic_write(LAPIC_REG_ESR, 0u);
    lapic_write(LAPIC_REG_ESR, 0u);

    uint32_t ver     = lapic_read(LAPIC_REG_VER);
    uint32_t max_lvt = (ver >> 16) & 0xFFu;
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (max_lvt >= 3u) lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
    if (max_lvt >= 4u) lapic_write(LAPIC_REG_LVT_PERF,  LAPIC_LVT_MASKED);
    if (max_lvt >= 5u) lapic_write(LAPIC_REG_LVT_THERM, LAPIC_LVT_MASKED);

    uint32_t nmis_applied = 0;
    for (uint32_t i = 0; i < acpi->nmi_count; i++) {
        const AcpiLapicNmiEntry *n = &acpi->nmis[i];
        int match = (n->is_x2apic && n->acpi_uid == 0xFFFFFFFFu) ||
                    (!n->is_x2apic && n->acpi_uid == 0xFFu) ||
                    (n->acpi_uid == bsp_acpi_uid);
        if (!match) continue;
        uint32_t lvt = LAPIC_LVT_NMI; /* Unmasked, NMI delivery mode */
        if ((n->flags & 0x3u) == 3u)        lvt |= LAPIC_LVT_POL_LOW;
        if (((n->flags >> 2) & 0x3u) == 3u) lvt |= LAPIC_LVT_TRIG_LEVEL;
        lapic_write((n->lint == 0u) ? LAPIC_REG_LVT_LINT0 : LAPIC_REG_LVT_LINT1, lvt);
        nmis_applied++;
    }

    /* S0.1: Calibrate LAPIC timer BEFORE masking 8259 PICs or routing IOAPIC pins
     * so the most likely failure path occurs prior to any external routing changes. */
    uint32_t tpm = 0u;
#ifdef DIMON_SELFTEST
    if (g_apic_fault_inject == APIC_FAULT_CALIB) {
        serial_printf("[TEST] apic_fail=calib: injecting LAPIC timer calibration failure.\n");
        tpm = 0u;
    } else
#endif
    {
        tpm = calibrate_lapic_via_hpet(acpi);
        if (tpm >= 10u) {
            g_calib_source = "HPET";
        } else {
            tpm = calibrate_lapic_via_pit_ch2();
            if (tpm >= 10u) {
                g_calib_source = "PIT";
            }
        }
    }
    if (tpm < 10u) {
        serial_printf("[APIC] LAPIC timer calibration failed (ticks/ms=%u); falling back to 8259 PIC.\n",
                      (unsigned)tpm);
        apic_abort_init(acpi, bsp_acpi_uid);
        return -1;
    }
    g_lapic_ticks_ms = tpm;

    /* Map and validate every IOAPIC from MADT (S0.4: reject pins > 240 and GSI overlap). */
    uint32_t io_bases[ACPI_MAX_IOAPICS];
    uint32_t io_pins[ACPI_MAX_IOAPICS];
    for (uint32_t i = 0; i < acpi->ioapic_count && i < ACPI_MAX_IOAPICS; i++) {
        void *mm = NULL;
#ifdef DIMON_SELFTEST
        if (g_apic_fault_inject == APIC_FAULT_IOAPIC_MAP) {
            serial_printf("[TEST] apic_fail=ioapic_map: injecting IOAPIC MMIO map failure.\n");
            mm = NULL;
        } else
#endif
        {
            mm = vmm_map_mmio((uint64_t)acpi->ioapics[i].mmio_addr, PAGE_SIZE, VMM_CACHE_UC);
        }
        if (!mm) {
            serial_printf("[APIC] Failed to map IOAPIC[%u] MMIO at 0x%08X; falling back to 8259 PIC.\n",
                          i, (unsigned)acpi->ioapics[i].mmio_addr);
            apic_abort_init(acpi, bsp_acpi_uid);
            return -1;
        }
        IoapicDev *dev = &g_ioapics[g_ioapic_count++];
        dev->mmio      = (volatile uint32_t *)mm;
        dev->phys      = acpi->ioapics[i].mmio_addr;
        dev->gsi_base  = acpi->ioapics[i].gsi_base;
        dev->id        = acpi->ioapics[i].ioapic_id;
        uint32_t iover = ioapic_read(dev, IOAPIC_REG_VER);
        uint32_t pins  = ((iover >> 16) & 0xFFu) + 1u;
        if (pins > 240u) {
            serial_printf("[APIC] Rejecting IOAPIC[%u]: invalid redirection count %u (> 240); falling back to 8259 PIC.\n",
                          i, (unsigned)pins);
            dev->max_redir = 0u;
            apic_abort_init(acpi, bsp_acpi_uid);
            return -1;
        }
        dev->max_redir = pins;
        io_bases[i]    = dev->gsi_base;
        io_pins[i]     = dev->max_redir;
        for (uint32_t pin = 0; pin < dev->max_redir; pin++) {
            ioapic_write_redir(dev, pin, IOAPIC_REDIR_MASKED | (0x20u + (pin & 0x7Fu)), 0u);
        }
    }
    if (apic_validate_ioapic_ranges(io_bases, io_pins, g_ioapic_count) != 0) {
        serial_printf("[APIC] Rejecting MADT: overlapping or invalid IOAPIC GSI ranges; falling back to 8259 PIC.\n");
        apic_abort_init(acpi, bsp_acpi_uid);
        return -1;
    }

    /* Mask both 8259 PICs completely so all external IRQs arrive solely via IOAPIC. */
    outb(0x21, 0xFFu); io_wait();
    outb(0xA1, 0xFFu); io_wait();

    /* Route PS/2 Keyboard (IRQ 1), PS/2 Mouse (IRQ 12), and Primary/Secondary ATA (IRQ 14/15). */
    uint32_t gsi_kbd = 0, gsi_mse = 0, gsi_ata0 = 0, gsi_ata1 = 0;
    uint16_t fl_kbd = 0, fl_mse = 0, fl_ata0 = 0, fl_ata1 = 0;
    int route_ok = 1;
#ifdef DIMON_SELFTEST
    if (g_apic_fault_inject == APIC_FAULT_ROUTE) {
        serial_printf("[TEST] apic_fail=route: injecting ISA IRQ routing failure.\n");
        route_ok = 0;
    } else
#endif
    {
        if (ioapic_route_isa_irq(acpi, 1u,  APIC_VEC_IRQ1_KBD,    g_bsp_lapic_id, &gsi_kbd,  &fl_kbd) != 0 ||
            ioapic_route_isa_irq(acpi, 12u, APIC_VEC_IRQ12_MOUSE, g_bsp_lapic_id, &gsi_mse,  &fl_mse) != 0 ||
            ioapic_route_isa_irq(acpi, 14u, APIC_VEC_IRQ14_ATA0,  g_bsp_lapic_id, &gsi_ata0, &fl_ata0) != 0 ||
            ioapic_route_isa_irq(acpi, 15u, APIC_VEC_IRQ15_ATA1,  g_bsp_lapic_id, &gsi_ata1, &fl_ata1) != 0) {
            route_ok = 0;
        }
    }
    if (!route_ok) {
        serial_printf("[APIC] Failed to route ISA IRQs through IOAPIC; falling back to 8259 PIC.\n");
        apic_abort_init(acpi, bsp_acpi_uid);
        return -1;
    }

    /* Start 1000 Hz periodic LAPIC timer on vector 0x30 (divider /16). */
    lapic_write(LAPIC_REG_TMR_DCR, 0x3u);
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_PERIODIC | APIC_VEC_LAPIC_TIMER);
    lapic_write(LAPIC_REG_TMR_ICR, g_lapic_ticks_ms);

    g_apic_active = 1;

    if (g_lapic_x2apic) {
        serial_printf("[APIC] LAPIC mode=x2APIC (MSR 0x800..0x83F%s) id=%u ver=0x%02X max_lvt=%u svr=0x%X lint_nmis=%u\n",
                      pre_x2apic ? ", firmware pre-enabled" : "",
                      (unsigned)g_bsp_lapic_id, (unsigned)(ver & 0xFFu),
                      (unsigned)max_lvt, (unsigned)lapic_read(LAPIC_REG_SVR),
                      (unsigned)nmis_applied);
    } else {
        serial_printf("[APIC] LAPIC mode=xAPIC (MMIO UC @ %p, phys=0x%llX) id=%u ver=0x%02X max_lvt=%u svr=0x%X lint_nmis=%u\n",
                      (const void *)g_lapic_mmio, (unsigned long long)acpi->lapic_phys,
                      (unsigned)g_bsp_lapic_id, (unsigned)(ver & 0xFFu),
                      (unsigned)max_lvt, (unsigned)lapic_read(LAPIC_REG_SVR),
                      (unsigned)nmis_applied);
    }
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        serial_printf("[APIC] IOAPIC[%u] mapped UC @ %p (phys=0x%08X, id=%u, pins=%u, gsi_base=%u)\n",
                      i, (const void *)g_ioapics[i].mmio, (unsigned)g_ioapics[i].phys,
                      (unsigned)g_ioapics[i].id, (unsigned)g_ioapics[i].max_redir,
                      (unsigned)g_ioapics[i].gsi_base);
    }
    serial_printf("[APIC] 8259 PICs masked (0xFF/0xFF); IOAPIC ISA routes: IRQ1->GSI%u(0x%02X,fl=0x%X) IRQ12->GSI%u(0x%02X,fl=0x%X) IRQ14->GSI%u(0x%02X,fl=0x%X) IRQ15->GSI%u(0x%02X,fl=0x%X)\n",
                  (unsigned)gsi_kbd,  (unsigned)APIC_VEC_IRQ1_KBD,    (unsigned)fl_kbd,
                  (unsigned)gsi_mse,  (unsigned)APIC_VEC_IRQ12_MOUSE, (unsigned)fl_mse,
                  (unsigned)gsi_ata0, (unsigned)APIC_VEC_IRQ14_ATA0,  (unsigned)fl_ata0,
                  (unsigned)gsi_ata1, (unsigned)APIC_VEC_IRQ15_ATA1,  (unsigned)fl_ata1);
    serial_printf("[APIC] LAPIC timer calibrated via %s: %u ticks/ms (1000 Hz periodic on vector 0x%02X)\n",
                  g_calib_source, (unsigned)g_lapic_ticks_ms, (unsigned)APIC_VEC_LAPIC_TIMER);

    return 0;
}

int         apic_is_active(void)          { return g_apic_active; }
int         apic_is_x2apic(void)          { return g_lapic_x2apic; }
uint32_t    apic_timer_ticks_per_ms(void) { return g_lapic_ticks_ms; }
const char *apic_timer_calib_source(void) { return g_calib_source; }

static void pit_ch2_delay_us_chunk(uint64_t us) {
    /* 1,193,182 Hz PIT channel 2 hardware countdown (max ~50 ms per chunk). */
    while (us > 0ULL) {
        uint64_t step = (us > 10000ULL) ? 10000ULL : us;
        uint64_t ticks64 = (step * 1193182ULL + 999999ULL) / 1000000ULL;
        if (ticks64 < 2ULL) ticks64 = 2ULL;
        if (ticks64 > 65535ULL) ticks64 = 65535ULL;
        uint16_t ticks = (uint16_t)ticks64;

        uint8_t gate = inb(0x61);
        outb(0x61, (uint8_t)(gate & 0xFCu));
        outb(0x43, 0xB0u);
        outb(0x42, (uint8_t)(ticks & 0xFFu));
        outb(0x42, (uint8_t)((ticks >> 8) & 0xFFu));
        outb(0x61, (uint8_t)((gate & 0xFCu) | 0x01u));
        while ((inb(0x61) & 0x20u) == 0u) {
            __asm__ volatile("pause");
        }
        outb(0x61, (uint8_t)(gate & 0xFCu));
        us -= step;
    }
}

void apic_delay_us(uint64_t us) {
    if (us == 0ULL) return;
    if (g_hpet_ready && g_hpet_mmio && g_hpet_period_fs != 0u) {
        while (us > 0ULL) {
            /* Chunk at 100 ms to avoid 64-bit multiplication overflow and 32-bit HPET wrap. */
            uint64_t step = (us > 100000ULL) ? 100000ULL : us;
            uint64_t target = (step * 1000000000ULL) / (uint64_t)g_hpet_period_fs;
            if (target == 0ULL) target = 1ULL;
            uint64_t t0 = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
            for (;;) {
                uint64_t t1 = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
                uint64_t elapsed = g_hpet_is_64bit
                                   ? (t1 - t0)
                                   : (uint64_t)(uint32_t)((uint32_t)t1 - (uint32_t)t0);
                if (elapsed >= target) break;
                __asm__ volatile("pause");
            }
            us -= step;
        }
        return;
    }

    if (g_tsc_per_10ms >= 10000ULL) {
        while (us > 0ULL) {
            uint64_t step = (us > 100000ULL) ? 100000ULL : us;
            uint64_t target_tsc = (step * g_tsc_per_10ms) / 10000ULL;
            if (target_tsc == 0ULL) target_tsc = 1ULL;
            uint64_t t0 = apic_rdtsc_serialized();
            uint32_t iters = 0;
            while ((apic_rdtsc_serialized() - t0) < target_tsc) {
                __asm__ volatile("pause");
                if ((++iters & 63u) == 0u) io_wait();
            }
            us -= step;
        }
        return;
    }

    pit_ch2_delay_us_chunk(us);
}

uint64_t apic_time_stamp(void) {
    if (g_hpet_ready && g_hpet_mmio && g_hpet_period_fs != 0u) {
        return *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
    }
    if (g_tsc_per_10ms >= 10000ULL) {
        return apic_rdtsc_serialized();
    }
    return 0ULL;
}

uint64_t apic_elapsed_us(uint64_t start_ts) {
    if (g_hpet_ready && g_hpet_mmio && g_hpet_period_fs != 0u) {
        uint64_t now = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
        uint64_t delta = g_hpet_is_64bit
                         ? (now - start_ts)
                         : (uint64_t)(uint32_t)((uint32_t)now - (uint32_t)start_ts);
        if (delta <= 0xFFFFFFFFULL && g_hpet_period_fs <= 100000000u) {
            return (delta * (uint64_t)g_hpet_period_fs) / 1000000000ULL;
        }
        uint64_t ticks_per_us = 1000000000ULL / (uint64_t)g_hpet_period_fs;
        if (ticks_per_us > 0ULL) return delta / ticks_per_us;
        return delta * ((uint64_t)g_hpet_period_fs / 1000000000ULL);
    }
    if (g_tsc_per_10ms >= 10000ULL) {
        uint64_t now = apic_rdtsc_serialized();
        uint64_t delta = now - start_ts;
        uint64_t tsc_per_us = g_tsc_per_10ms / 10000ULL;
        if (tsc_per_us == 0ULL) tsc_per_us = 1ULL;
        return delta / tsc_per_us;
    }
    return 0ULL;
}

int apic_init_ap(const AcpiInfo *acpi, uint32_t acpi_uid, uint32_t *out_apic_id) {
    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    if ((d1 & (1u << 9)) == 0u) return -1;

    uint64_t apic_base = apic_rdmsr(MSR_IA32_APIC_BASE);
    if (g_lapic_x2apic) {
        if ((c1 & (1u << 21)) == 0u && !(apic_base & APIC_BASE_X2APIC)) {
            return -1; /* AP lacks x2APIC while BSP operates in x2APIC mode */
        }
        if (!(apic_base & APIC_BASE_GLOBAL_EN) || !(apic_base & APIC_BASE_X2APIC)) {
            apic_base |= (APIC_BASE_GLOBAL_EN | APIC_BASE_X2APIC);
            apic_wrmsr(MSR_IA32_APIC_BASE, apic_base);
        }
    } else {
        if (apic_base & APIC_BASE_X2APIC) {
            return -1; /* Cannot revert firmware-enabled x2APIC back to xAPIC */
        }
        if (!(apic_base & APIC_BASE_GLOBAL_EN)) {
            apic_base |= APIC_BASE_GLOBAL_EN;
            apic_wrmsr(MSR_IA32_APIC_BASE, apic_base);
        }
        if (!g_lapic_mmio) return -1;
    }

    uint32_t my_id = lapic_id();
    if (out_apic_id) *out_apic_id = my_id;

    lapic_write(LAPIC_REG_TPR, 0u);
    lapic_write(LAPIC_REG_SVR, LAPIC_SVR_ENABLE | APIC_VEC_SPURIOUS);
    lapic_write(LAPIC_REG_ESR, 0u);
    lapic_write(LAPIC_REG_ESR, 0u);

    uint32_t ver     = lapic_read(LAPIC_REG_VER);
    uint32_t max_lvt = (ver >> 16) & 0xFFu;
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);
    lapic_write(LAPIC_REG_TMR_ICR, 0u);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
    if (max_lvt >= 3u) lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
    if (max_lvt >= 4u) lapic_write(LAPIC_REG_LVT_PERF,  LAPIC_LVT_MASKED);
    if (max_lvt >= 5u) lapic_write(LAPIC_REG_LVT_THERM, LAPIC_LVT_MASKED);

    /* Configure LINT1 as NMI according to MADT entries matching this AP's ACPI UID
     * (or wildcard 0xFF / 0xFFFFFFFF); LINT0 stays strictly masked on APs. */
    if (acpi) {
        for (uint32_t i = 0; i < acpi->nmi_count; i++) {
            const AcpiLapicNmiEntry *n = &acpi->nmis[i];
            if (n->lint != 1u) continue;
            int match = (n->is_x2apic && n->acpi_uid == 0xFFFFFFFFu) ||
                        (!n->is_x2apic && n->acpi_uid == 0xFFu) ||
                        (acpi_uid != 0xFFFFFFFFu && n->acpi_uid == acpi_uid);
            if (!match) continue;
            uint32_t lvt = LAPIC_LVT_NMI;
            if ((n->flags & 0x3u) == 3u)        lvt |= LAPIC_LVT_POL_LOW;
            if (((n->flags >> 2) & 0x3u) == 3u) lvt |= LAPIC_LVT_TRIG_LEVEL;
            lapic_write(LAPIC_REG_LVT_LINT1, lvt);
            break;
        }
    }

    return 0;
}

int apic_calibrate_ap_timer(uint32_t *out_ticks_ms, const char **out_source) {
    if (!g_apic_active) return -1;
    uint32_t ticks_ms = 0u;
    const char *src = "NONE";

    if (g_hpet_ready && g_hpet_mmio && g_hpet_period_fs != 0u) {
        const uint64_t fs_10ms = 10000000000000ULL;
        uint64_t target_ticks = fs_10ms / (uint64_t)g_hpet_period_fs;
        if (target_ticks > 0ULL) {
            lapic_write(LAPIC_REG_TMR_DCR, 0x3u); /* Divide by 16 */
            lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);

            uint64_t t_start = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
            lapic_write(LAPIC_REG_TMR_ICR, 0xFFFFFFFFu);

            uint64_t elapsed_hpet = 0;
            for (uint64_t guard = 0; guard < 200000000ULL; guard++) {
                uint64_t t_now = *(const volatile uint64_t *)(g_hpet_mmio + HPET_REG_MAIN_CNT);
                elapsed_hpet = g_hpet_is_64bit
                               ? (t_now - t_start)
                               : (uint64_t)(uint32_t)((uint32_t)t_now - (uint32_t)t_start);
                if (elapsed_hpet >= target_ticks) break;
                __asm__ volatile("pause");
            }

            uint32_t ccr = lapic_read(LAPIC_REG_TMR_CCR);
            lapic_write(LAPIC_REG_TMR_ICR, 0u);
            if (elapsed_hpet >= target_ticks && ccr != 0u && ccr < 0xFFFFFFFFu) {
                ticks_ms = (0xFFFFFFFFu - ccr) / 10u;
                src = "HPET";
            }
        }
    }

    if (ticks_ms == 0u) {
        /* PIT ch2 fallback when HPET is unavailable (APs bring up sequentially at boot). */
        const uint16_t pit_10ms = 11932u;
        uint8_t gate = inb(0x61);
        outb(0x61, (uint8_t)(gate & 0xFCu));
        outb(0x43, 0xB0u);
        outb(0x42, (uint8_t)(pit_10ms & 0xFFu));
        outb(0x42, (uint8_t)((pit_10ms >> 8) & 0xFFu));

        lapic_write(LAPIC_REG_TMR_DCR, 0x3u);
        lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | APIC_VEC_LAPIC_TIMER);

        outb(0x61, (uint8_t)((gate & 0xFCu) | 0x01u));
        lapic_write(LAPIC_REG_TMR_ICR, 0xFFFFFFFFu);
        int done = 0;
        for (uint64_t guard = 0; guard < 200000000ULL; guard++) {
            if ((inb(0x61) & 0x20u) != 0u) { done = 1; break; }
            __asm__ volatile("pause");
        }
        uint32_t ccr = lapic_read(LAPIC_REG_TMR_CCR);
        lapic_write(LAPIC_REG_TMR_ICR, 0u);
        outb(0x61, (uint8_t)(gate & 0xFCu));
        if (done && ccr != 0u && ccr < 0xFFFFFFFFu) {
            ticks_ms = (0xFFFFFFFFu - ccr) / 10u;
            src = "PIT";
        }
    }

    if (ticks_ms == 0u) return -1;
    if (out_ticks_ms) *out_ticks_ms = ticks_ms;
    if (out_source)   *out_source   = src;
    return 0;
}

void apic_start_ap_timer(uint32_t ticks_per_ms) {
    if (!g_apic_active || ticks_per_ms == 0u) return;
    lapic_write(LAPIC_REG_TMR_DCR, 0x3u); /* Divide by 16 */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_PERIODIC | APIC_VEC_LAPIC_TIMER);
    lapic_write(LAPIC_REG_TMR_ICR, ticks_per_ms);
}

#define LAPIC_ICR_DELIV_STATUS (1u << 12)

static int lapic_icr_wait_idle(uint64_t timeout_us) {
    if (g_lapic_x2apic) return 0;
    if (!g_lapic_mmio) return -1;
    if ((g_lapic_mmio[LAPIC_REG_ICR_LO >> 2] & LAPIC_ICR_DELIV_STATUS) == 0u) {
        return 0;
    }
    uint64_t waited = 0;
    while (waited < timeout_us) {
        apic_delay_us(10u);
        waited += 10u;
        if ((g_lapic_mmio[LAPIC_REG_ICR_LO >> 2] & LAPIC_ICR_DELIV_STATUS) == 0u) {
            return 0;
        }
    }
    return -1;
}

static int lapic_send_icr(uint32_t dest_apic_id, uint32_t icr_lo) {
    if (!g_apic_active) return -1;
    if (g_lapic_x2apic) {
        /* Intel SDM Vol 3A §10.12.9: serialize memory stores before non-serializing
         * WRMSR to IA32_X2APIC_ICR (MSR 0x830). */
        __asm__ volatile("mfence\n\tlfence" : : : "memory");
        uint64_t icr = ((uint64_t)dest_apic_id << 32) | (uint64_t)icr_lo;
        apic_wrmsr(apic_x2apic_msr_for_reg(LAPIC_REG_ICR_LO), icr);
        return 0;
    }
    if (!g_lapic_mmio) return -1;
    if (dest_apic_id > 255u) return -1;

    uintptr_t fl = irq_save();
    if (lapic_icr_wait_idle(50000u) != 0) {
        irq_restore(fl);
        return -1;
    }
    g_lapic_mmio[LAPIC_REG_ICR_HI >> 2] = (dest_apic_id & 0xFFu) << 24;
    g_lapic_mmio[LAPIC_REG_ICR_LO >> 2] = icr_lo;
    (void)g_lapic_mmio[LAPIC_REG_ID >> 2];
    int rc = lapic_icr_wait_idle(50000u);
    irq_restore(fl);
    return rc;
}

int apic_send_init_ipi(uint32_t apic_id) {
    /* Delivery Mode = INIT (5), Level = Assert (1), Trigger = Level (1). */
    return lapic_send_icr(apic_id, 0x0000C500u);
}

int apic_send_sipi(uint32_t apic_id, uint8_t vector) {
    /* Delivery Mode = StartUp (6), Level = Assert (1), Trigger = Edge (0). */
    return lapic_send_icr(apic_id, 0x00004600u | (uint32_t)vector);
}

int apic_send_ipi(uint32_t apic_id, uint8_t vector) {
    /* Delivery Mode = Fixed (0), Level = Assert (1), Trigger = Edge (0). */
    return lapic_send_icr(apic_id, 0x00004000u | (uint32_t)vector);
}

int apic_send_nmi_ipi(uint32_t apic_id) {
    /* Delivery Mode = NMI (4), Level = Assert (1), Trigger = Edge (0). */
    return lapic_send_icr(apic_id, 0x00004400u);
}
