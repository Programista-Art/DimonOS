#include "smp.h"
#include "apic.h"
#include "mm.h"
#include "io.h"
#include "fpu.h"
#include "../../lock.h"
#include <stdint.h>
#include <stddef.h>

void *memset(void *s, int c, size_t n);
void *memcpy(void *dest, const void *src, size_t n);
void  serial_printf(const char *fmt, ...);
const char *kernel_cmdline(void);

static int smp_memeq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

extern uint32_t g_cpu_count;

/* Symbols exported by arch/x86/ap_trampoline.S */
extern const uint8_t ap_trampoline_start[];
extern const uint8_t ap_trampoline_end[];
extern const uint8_t ap_trampoline_pm32[];
extern const uint8_t ap_trampoline_lm64[];
extern const uint8_t ap_trampoline_gdt[];
extern const uint8_t ap_trampoline_gdt_ptr[];
extern const uint8_t ap_trampoline_pm32_ptr[];
extern const uint8_t ap_trampoline_lm64_ptr[];
extern const uint8_t ap_trampoline_data[];
extern void ap_entry64(void);

/* MSR addresses for control-register, syscall, PAT, and MTRR parity checks. */
#define MSR_IA32_EFER          0xC0000080u
#define MSR_IA32_STAR          0xC0000081u
#define MSR_IA32_LSTAR         0xC0000082u
#define MSR_IA32_FMASK         0xC0000084u
#define MSR_IA32_MTRRCAP       0x000000FEu
#define MSR_IA32_MTRR_DEF_TYPE 0x000002FFu
#define MSR_IA32_MTRR_PHYSBASE 0x00000200u
#define MSR_IA32_MTRR_PHYSMASK 0x00000201u

#define CR0_TS_BIT             (1ULL << 3)
#define CR4_OSFXSR_BIT         (1ULL << 9)
#define CR4_OSXMMEXCPT_BIT     (1ULL << 10)
#define CR4_OSXSAVE_BIT        (1ULL << 18)
#define CR4_SMEP_BIT           (1ULL << 20)
#define CR4_SMAP_BIT           (1ULL << 21)

#define SMP_MAX_MTRR_VAR       16u
#define SMP_NUM_MTRR_FIX       11u

static const uint32_t g_mtrr_fix_msrs[SMP_NUM_MTRR_FIX] = {
    0x250u, 0x258u, 0x259u,
    0x268u, 0x269u, 0x26Au, 0x26Bu, 0x26Cu, 0x26Du, 0x26Eu, 0x26Fu
};

/* Layout must match exact offsets in arch/x86/ap_trampoline.S! */
typedef struct {
    uint64_t temp_cr3;       /* +0x00 ( 0) */
    uint64_t kernel_cr3;     /* +0x08 ( 8) */
    uint64_t stack_top;      /* +0x10 (16) */
    uint64_t cpu_ptr;        /* +0x18 (24) */
    uint64_t entry_vma;      /* +0x20 (32) */
    uint64_t attempt_token;  /* +0x28 (40) */
    uint64_t hhdm_data_va;   /* +0x30 (48) */
    uint32_t target_apic_id; /* +0x38 (56) */
    uint32_t use_x2apic;     /* +0x3C (60) */
} __attribute__((packed)) ApTrampolineData;

_Static_assert(offsetof(ApTrampolineData, temp_cr3) == 0,        "temp_cr3 offset");
_Static_assert(offsetof(ApTrampolineData, kernel_cr3) == 8,      "kernel_cr3 offset");
_Static_assert(offsetof(ApTrampolineData, stack_top) == 16,      "stack_top offset");
_Static_assert(offsetof(ApTrampolineData, cpu_ptr) == 24,        "cpu_ptr offset");
_Static_assert(offsetof(ApTrampolineData, entry_vma) == 32,      "entry_vma offset");
_Static_assert(offsetof(ApTrampolineData, attempt_token) == 40,  "attempt_token offset");
_Static_assert(offsetof(ApTrampolineData, hhdm_data_va) == 48,   "hhdm_data_va offset");
_Static_assert(offsetof(ApTrampolineData, target_apic_id) == 56, "target_apic_id offset");
_Static_assert(offsetof(ApTrampolineData, use_x2apic) == 60,     "use_x2apic offset");
_Static_assert(sizeof(ApTrampolineData) == 64,                   "ApTrampolineData size");

typedef struct {
    uint64_t cr0;
    uint64_t cr4;
    uint64_t efer;
    uint64_t xcr0;
    uint64_t pat;
    uint64_t star;
    uint64_t lstar;
    uint64_t fmask;
    int      has_smep;
    int      has_smap;
    int      has_xsave;
    int      has_pat;
    int      has_mtrr;
    uint64_t mtrrcap;
    uint64_t mtrr_def_type;
    uint32_t mtrr_vcnt;
    int      mtrr_has_fix;
    uint64_t mtrr_fix[SMP_NUM_MTRR_FIX];
    uint64_t mtrr_var_base[SMP_MAX_MTRR_VAR];
    uint64_t mtrr_var_mask[SMP_MAX_MTRR_VAR];
} BspBaseline;

static BspBaseline       g_bsp_base;
static const AcpiInfo   *g_smp_acpi        = NULL;
static uint64_t          g_tramp_phys      = 0;
static uint64_t          g_tramp_pml4_phys = 0;
static ApTrampolineData *g_tramp_data      = NULL;
static uint64_t          g_attempt_seq     = 0;
static uint32_t          g_bsp_apic_id     = 0;
static int               g_smp_off_cmd     = 0;
static uint32_t          g_maxcpus_cmd     = SMP_MAX_CPUS;
static uint32_t          g_online_cap_cnt  = 0;
static int               g_ipi_pong_en     = 0;
static SmpEnumCpu        g_enum_scratch[SMP_MAX_CPUS];
#ifdef DIMON_SELFTEST
static int               g_selftest_fail_ap_idx    = -1;
static uint32_t          g_selftest_panic_cpu      = 0u;
static uint64_t          g_selftest_busy_mask      = 0ULL;
static uint32_t          g_selftest_busy_entered   = 0u;
void smp_set_selftest_fail_ap(int cpu_idx) { g_selftest_fail_ap_idx = cpu_idx; }
uint32_t smp_selftest_busy_entered(void) {
    return __atomic_load_n(&g_selftest_busy_entered, __ATOMIC_ACQUIRE);
}
void smp_trigger_selftest_panic(uint32_t target_cpu, uint64_t busy_mask) {
    __atomic_store_n(&g_selftest_busy_entered, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_selftest_busy_mask, busy_mask, __ATOMIC_RELEASE);
    __atomic_store_n(&g_selftest_panic_cpu, target_cpu, __ATOMIC_RELEASE);
}
#endif

static inline uint64_t smp_rdmsr(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void smp_wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static inline uint64_t smp_read_cr0(void) {
    uint64_t v = 0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(v));
    return v;
}

static inline void smp_write_cr0(uint64_t v) {
    __asm__ volatile("movq %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint64_t smp_read_cr4(void) {
    uint64_t v = 0;
    __asm__ volatile("movq %%cr4, %0" : "=r"(v));
    return v;
}

static inline void smp_write_cr4(uint64_t v) {
    __asm__ volatile("movq %0, %%cr4" : : "r"(v) : "memory");
}

static inline uint64_t smp_xgetbv0(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0u));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void smp_xsetbv0(uint64_t v) {
    uint32_t lo = (uint32_t)(v & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(v >> 32);
    __asm__ volatile("xsetbv" : : "c"(0u), "a"(lo), "d"(hi) : "memory");
}

static inline void smp_flush_tlb_local(void) {
    uint64_t cr3 = 0;
    __asm__ volatile("movq %%cr3, %0\n\tmovq %0, %%cr3" : "=&r"(cr3) : : "memory");
}

void smp_parse_cmdline(const char *cmdline, int *out_smp_off, uint32_t *out_maxcpus) {
    int smp_off = 0;
    uint32_t maxcpus = SMP_MAX_CPUS;

    if (cmdline) {
        const char *p = cmdline;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            const char *start = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            size_t len = (size_t)(p - start);
            if (len == 0) break;

            if (len == 7 && smp_memeq(start, "smp=off", 7)) {
                smp_off = 1;
            } else if (len > 8 && smp_memeq(start, "maxcpus=", 8)) {
                uint64_t val = 0;
                int ok = 1;
                for (size_t i = 8; i < len; i++) {
                    char c = start[i];
                    if (c < '0' || c > '9') { ok = 0; break; }
                    val = val * 10ULL + (uint64_t)(c - '0');
                    if (val > 100000ULL) { ok = 0; break; }
                }
                if (!ok || val < 1ULL) {
                    serial_printf("[WARN] SMP: ignoring invalid maxcpus= token (must be >= 1)\n");
                } else {
                    if (val > SMP_MAX_CPUS) val = SMP_MAX_CPUS;
                    maxcpus = (uint32_t)val;
                }
            }
        }
    }

    if (out_smp_off) *out_smp_off = smp_off;
    if (out_maxcpus) *out_maxcpus = maxcpus;
}

void smp_enumerate_madt(const AcpiInfo *acpi, uint32_t bsp_apic_id,
                        SmpEnumCpu *out, uint32_t max_out,
                        SmpEnumSummary *summary, int verbose) {
    SmpEnumSummary sum;
    memset(&sum, 0, sizeof(sum));

    if (!out || max_out == 0u) {
        if (summary) *summary = sum;
        return;
    }

    /* Slot 0 is ALWAYS the live BSP identified by hardware lapic_id(), never MADT order. */
    memset(&out[0], 0, sizeof(out[0]));
    out[0].apic_id       = bsp_apic_id;
    out[0].acpi_uid      = 0xFFFFFFFFu;
    out[0].initial_state = CPU_ONLINE;
    out[0].is_bsp        = 1u;
    out[0].is_x2apic     = 0u;
    sum.total            = 1u;

    int bsp_seen = 0;
    if (acpi && acpi->valid && acpi->has_madt) {
        for (uint32_t i = 0; i < acpi->cpu_count; i++) {
            const AcpiCpuEntry *e = &acpi->cpus[i];
            int enabled    = (e->flags & 1u) != 0u;
            int online_cap = (e->flags & 2u) != 0u;

            if (!enabled && !online_cap) {
                sum.disabled_ignored++;
                continue;
            }

            /* Check match with live BSP APIC ID first. */
            if (e->apic_id == bsp_apic_id) {
                if (!bsp_seen) {
                    bsp_seen          = 1;
                    sum.bsp_in_madt   = 1;
                    out[0].acpi_uid   = e->acpi_uid;
                    out[0].is_x2apic  = e->is_x2apic;
                } else {
                    sum.dup_ignored++;
                    if (verbose) {
                        serial_printf("[WARN] SMP: duplicate MADT entry for BSP APIC ID %u ignored.\n",
                                      (unsigned)e->apic_id);
                    }
                }
                continue;
            }

            /* Reject duplicate APIC IDs among already-accepted entries. */
            int dup = 0;
            for (uint32_t j = 1u; j < sum.total; j++) {
                if (out[j].apic_id == e->apic_id) {
                    dup = 1;
                    break;
                }
            }
            if (dup) {
                sum.dup_ignored++;
                if (verbose) {
                    serial_printf("[WARN] SMP: duplicate MADT APIC ID %u ignored.\n",
                                  (unsigned)e->apic_id);
                }
                continue;
            }

            if (sum.total >= max_out) continue;

            SmpEnumCpu *dst = &out[sum.total++];
            memset(dst, 0, sizeof(*dst));
            dst->apic_id   = e->apic_id;
            dst->acpi_uid  = e->acpi_uid;
            dst->is_bsp    = 0u;
            dst->is_x2apic = e->is_x2apic;
            if (enabled) {
                dst->initial_state = CPU_OFFLINE;
                sum.enabled_aps++;
            } else {
                dst->initial_state = CPU_ONLINE_CAPABLE;
                sum.online_capable++;
            }
        }
    }

    if (acpi && acpi->valid && acpi->has_madt && !sum.bsp_in_madt && verbose) {
        serial_printf("[WARN] SMP: BSP APIC ID %u not found in MADT; continuing with BSP at slot 0.\n",
                      (unsigned)bsp_apic_id);
    }

    if (summary) *summary = sum;
}

static void smp_capture_bsp_baseline(CpuLocal *bsp) {
    memset(&g_bsp_base, 0, sizeof(g_bsp_base));

    g_bsp_base.cr0   = smp_read_cr0();
    g_bsp_base.cr4   = smp_read_cr4();
    g_bsp_base.efer  = smp_rdmsr(MSR_IA32_EFER);
    g_bsp_base.star  = smp_rdmsr(MSR_IA32_STAR);
    g_bsp_base.lstar = smp_rdmsr(MSR_IA32_LSTAR);
    g_bsp_base.fmask = smp_rdmsr(MSR_IA32_FMASK);

    g_bsp_base.has_smep  = (g_bsp_base.cr4 & CR4_SMEP_BIT) != 0ULL;
    g_bsp_base.has_smap  = (g_bsp_base.cr4 & CR4_SMAP_BIT) != 0ULL;
    g_bsp_base.has_xsave = (g_bsp_base.cr4 & CR4_OSXSAVE_BIT) != 0ULL;
    g_bsp_base.has_pat   = vmm_pat_supported();

    if (g_bsp_base.has_xsave) {
        g_bsp_base.xcr0 = smp_xgetbv0();
    } else {
        g_bsp_base.xcr0 = 0ULL;
    }
    if (g_bsp_base.has_pat) {
        g_bsp_base.pat = smp_rdmsr(MSR_IA32_PAT);
    }

    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    g_bsp_base.has_mtrr = (d1 & (1u << 12)) != 0u;
    if (g_bsp_base.has_mtrr) {
        g_bsp_base.mtrrcap       = smp_rdmsr(MSR_IA32_MTRRCAP);
        g_bsp_base.mtrr_def_type = smp_rdmsr(MSR_IA32_MTRR_DEF_TYPE);
        uint32_t vcnt = (uint32_t)(g_bsp_base.mtrrcap & 0xFFu);
        if (vcnt > SMP_MAX_MTRR_VAR) vcnt = SMP_MAX_MTRR_VAR;
        g_bsp_base.mtrr_vcnt = vcnt;
        g_bsp_base.mtrr_has_fix = ((g_bsp_base.mtrrcap & (1ULL << 8)) != 0ULL) &&
                                  ((g_bsp_base.mtrr_def_type & (1ULL << 10)) != 0ULL);
        if (g_bsp_base.mtrr_has_fix) {
            for (uint32_t i = 0; i < SMP_NUM_MTRR_FIX; i++) {
                g_bsp_base.mtrr_fix[i] = smp_rdmsr(g_mtrr_fix_msrs[i]);
            }
        }
        for (uint32_t i = 0; i < vcnt; i++) {
            g_bsp_base.mtrr_var_base[i] = smp_rdmsr(MSR_IA32_MTRR_PHYSBASE + i * 2u);
            g_bsp_base.mtrr_var_mask[i] = smp_rdmsr(MSR_IA32_MTRR_PHYSMASK + i * 2u);
        }
    }

    /* Record matching snapshots on BSP CpuLocal for uniform parity verification. */
    bsp->snap_cr0   = g_bsp_base.cr0;
    bsp->snap_cr4   = g_bsp_base.cr4;
    bsp->snap_efer  = g_bsp_base.efer;
    bsp->snap_xcr0  = g_bsp_base.xcr0;
    bsp->snap_pat   = g_bsp_base.pat;
    bsp->snap_star  = g_bsp_base.star;
    bsp->snap_lstar = g_bsp_base.lstar;
    bsp->snap_fmask = g_bsp_base.fmask;
}

static uint32_t smp_compare_ap_mtrrs(void) {
    if (!g_bsp_base.has_mtrr) return 0u;
    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    if ((d1 & (1u << 12)) == 0u) return 1u;

    uint32_t mismatches = 0u;
    uint64_t cap = smp_rdmsr(MSR_IA32_MTRRCAP);
    uint64_t def = smp_rdmsr(MSR_IA32_MTRR_DEF_TYPE);
    if (cap != g_bsp_base.mtrrcap)       mismatches++;
    if (def != g_bsp_base.mtrr_def_type) mismatches++;

    int ap_has_fix = ((cap & (1ULL << 8)) != 0ULL) && ((def & (1ULL << 10)) != 0ULL);
    if (ap_has_fix && g_bsp_base.mtrr_has_fix) {
        for (uint32_t i = 0; i < SMP_NUM_MTRR_FIX; i++) {
            if (smp_rdmsr(g_mtrr_fix_msrs[i]) != g_bsp_base.mtrr_fix[i]) {
                mismatches++;
            }
        }
    } else if (ap_has_fix != g_bsp_base.mtrr_has_fix) {
        mismatches++;
    }

    uint32_t ap_vcnt = (uint32_t)(cap & 0xFFu);
    if (ap_vcnt > SMP_MAX_MTRR_VAR) ap_vcnt = SMP_MAX_MTRR_VAR;
    uint32_t common = (ap_vcnt < g_bsp_base.mtrr_vcnt) ? ap_vcnt : g_bsp_base.mtrr_vcnt;
    for (uint32_t i = 0; i < common; i++) {
        uint64_t b = smp_rdmsr(MSR_IA32_MTRR_PHYSBASE + i * 2u);
        uint64_t m = smp_rdmsr(MSR_IA32_MTRR_PHYSMASK + i * 2u);
        if (b != g_bsp_base.mtrr_var_base[i] || m != g_bsp_base.mtrr_var_mask[i]) {
            mismatches++;
        }
    }
    return mismatches;
}

static int smp_setup_trampoline(void) {
    if (g_tramp_data && g_tramp_phys && g_tramp_pml4_phys) return 0;

    uint64_t tramp_phys = pmm_ap_trampoline_phys();
    if (tramp_phys < PAGE_SIZE || tramp_phys >= 0xA0000ULL || (tramp_phys & (PAGE_SIZE - 1ULL)) != 0ULL) {
        serial_printf("[WARN] SMP: no valid <1 MiB trampoline page available; skipping AP bringup.\n");
        return -1;
    }

    size_t tramp_size = (size_t)(ap_trampoline_end - ap_trampoline_start);
    if (tramp_size == 0 || tramp_size > PAGE_SIZE) {
        serial_printf("[WARN] SMP: trampoline size %llu exceeds 4096 B; skipping AP bringup.\n",
                      (unsigned long long)tramp_size);
        return -1;
    }

    uint8_t *tramp_va = (uint8_t *)vmm_phys_to_hhdm(tramp_phys);
    if (!tramp_va) {
        serial_printf("[WARN] SMP: trampoline phys 0x%llX not in HHDM; skipping AP bringup.\n",
                      (unsigned long long)tramp_phys);
        return -1;
    }

    uint64_t temp_pml4 = vmm_create_trampoline_pml4(tramp_phys);
    if (!temp_pml4) {
        serial_printf("[WARN] SMP: failed to create temporary trampoline PML4; skipping AP bringup.\n");
        return -1;
    }

    memset(tramp_va, 0, PAGE_SIZE);
    memcpy(tramp_va, ap_trampoline_start, tramp_size);

    size_t gdt_off      = (size_t)(ap_trampoline_gdt      - ap_trampoline_start);
    size_t gdt_ptr_off  = (size_t)(ap_trampoline_gdt_ptr  - ap_trampoline_start);
    size_t pm32_off     = (size_t)(ap_trampoline_pm32     - ap_trampoline_start);
    size_t pm32_ptr_off = (size_t)(ap_trampoline_pm32_ptr - ap_trampoline_start);
    size_t lm64_off     = (size_t)(ap_trampoline_lm64     - ap_trampoline_start);
    size_t lm64_ptr_off = (size_t)(ap_trampoline_lm64_ptr - ap_trampoline_start);
    size_t data_off     = (size_t)(ap_trampoline_data     - ap_trampoline_start);

    /* Patch 32-bit physical pointers inside the copied trampoline data area. */
    uint32_t gdt_phys  = (uint32_t)(tramp_phys + gdt_off);
    uint32_t pm32_phys = (uint32_t)(tramp_phys + pm32_off);
    uint32_t lm64_phys = (uint32_t)(tramp_phys + lm64_off);
    memcpy(tramp_va + gdt_ptr_off + 2u, &gdt_phys,  sizeof(uint32_t));
    memcpy(tramp_va + pm32_ptr_off,     &pm32_phys, sizeof(uint32_t));
    memcpy(tramp_va + lm64_ptr_off,     &lm64_phys, sizeof(uint32_t));

    ApTrampolineData *td = (ApTrampolineData *)(void *)(tramp_va + data_off);
    memset(td, 0, sizeof(*td));
    td->temp_cr3      = temp_pml4;
    td->kernel_cr3    = vmm_kernel_as()->pml4_phys;
    td->entry_vma     = (uint64_t)(uintptr_t)&ap_entry64;
    td->attempt_token = 0ULL;
    td->hhdm_data_va  = (uint64_t)(uintptr_t)td;
    td->use_x2apic    = (uint32_t)(apic_is_x2apic() ? 1u : 0u);

    g_tramp_phys      = tramp_phys;
    g_tramp_pml4_phys = temp_pml4;
    g_tramp_data      = td;
    return 0;
}

static void ap_halt_failed(CpuLocal *cpu, const char *reason) {
    serial_printf("[SMP] AP cpu=%u apic_id=%u refused online: %s\n",
                  (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id, reason);
    __atomic_store_n(&cpu->state, CPU_FAILED, __ATOMIC_RELEASE);
    for (;;) {
        cli();
        hlt();
    }
}

/* C entry point executed on each Application Processor with its own 16-byte aligned
 * kernel stack, master kernel CR3 active, and interrupts masked (IF=0).
 * Compiled with -mgeneral-regs-only -mno-sse -mno-80387 so no SSE/x87 runs before CR4.OSFXSR. */
void ap_main_c(CpuLocal *cpu, uint64_t token) __attribute__((noreturn));
void ap_main_c(CpuLocal *cpu, uint64_t token) {
    /* Re-verify attempt token against CpuLocal before mutating any state. */
    if (!cpu || token == 0ULL ||
        __atomic_load_n(&cpu->expected_token, __ATOMIC_ACQUIRE) != token) {
        for (;;) {
            cli();
            hlt();
        }
    }

    /* Report C entry immediately so BSP suppresses any unnecessary 2nd SIPI. */
    __atomic_store_n(&cpu->entered, 1, __ATOMIC_RELEASE);

    /* Load this AP's private GDT, segments, 64-bit TSS, GS_BASE=&g_cpus[idx], and shared IDT. */
    cpu_load_gdt_tss_gs(cpu);
    idt_load_shared();

    /* Mandatory feature parity check against BSP-enabled features. */
#ifdef DIMON_SELFTEST
    if (g_selftest_fail_ap_idx > 0 && cpu->cpu_index == (uint32_t)g_selftest_fail_ap_idx) {
        ap_halt_failed(cpu, "selftest injected parity failure (S0.1)");
    }
#endif
    uint32_t max_leaf = 0, b0 = 0, c0 = 0, d0 = 0;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(b0), "=c"(c0), "=d"(d0) : "a"(0u));
    if (max_leaf < 1u) {
        ap_halt_failed(cpu, "CPUID leaf 1 unsupported");
    }

    uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
    __asm__ volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
    uint32_t aext = 0x80000001u, bext = 0, cext = 0, dext = 0;
    __asm__ volatile("cpuid" : "+a"(aext), "=b"(bext), "=c"(cext), "=d"(dext));

    if ((dext & (1u << 20)) == 0u) ap_halt_failed(cpu, "missing NX/XD");
    if ((d1 & (1u << 24)) == 0u || (d1 & (1u << 25)) == 0u || (d1 & (1u << 26)) == 0u) {
        ap_halt_failed(cpu, "missing FXSR/SSE/SSE2");
    }
    if (g_bsp_base.has_pat && (d1 & (1u << 16)) == 0u) {
        ap_halt_failed(cpu, "missing PAT");
    }
    if (g_bsp_base.has_smep || g_bsp_base.has_smap) {
        if (max_leaf < 7u) ap_halt_failed(cpu, "missing CPUID leaf 7 (SMEP/SMAP)");
        uint32_t a7 = 7u, b7 = 0, c7 = 0u, d7 = 0;
        __asm__ volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "=d"(d7));
        if (g_bsp_base.has_smep && (b7 & (1u << 7)) == 0u)  ap_halt_failed(cpu, "missing SMEP");
        if (g_bsp_base.has_smap && (b7 & (1u << 20)) == 0u) ap_halt_failed(cpu, "missing SMAP");
    }
    if (g_bsp_base.has_xsave) {
        if ((c1 & (1u << 26)) == 0u || max_leaf < 0xDu) {
            ap_halt_failed(cpu, "missing XSAVE");
        }
        uint32_t ad = 0xDu, bd = 0, cd = 0u, dd = 0;
        __asm__ volatile("cpuid" : "+a"(ad), "=b"(bd), "+c"(cd), "=d"(dd));
        uint64_t supported_xcr0 = ((uint64_t)dd << 32) | (uint64_t)ad;
        if ((supported_xcr0 & g_bsp_base.xcr0) != g_bsp_base.xcr0) {
            ap_halt_failed(cpu, "unsupported BSP XCR0 feature mask");
        }
    }

    /* Program identical IA32_PAT before enabling full kernel execution. */
    if (g_bsp_base.has_pat) {
        smp_wrmsr(MSR_IA32_PAT, g_bsp_base.pat);
        smp_flush_tlb_local();
    }

    /* Program identical EFER (LME, NXE, SCE), CR4 (OSFXSR, OSXMMEXCPT, OSXSAVE, SMEP, SMAP),
     * XCR0, final CR0 (including CR0.TS parity), and STAR/LSTAR/FMASK. */
    smp_wrmsr(MSR_IA32_EFER, g_bsp_base.efer);
    smp_write_cr0(g_bsp_base.cr0 & ~CR0_TS_BIT);
    smp_write_cr4(g_bsp_base.cr4);
    if (g_bsp_base.has_xsave) {
        smp_xsetbv0(g_bsp_base.xcr0);
    }
    smp_write_cr0(g_bsp_base.cr0);
    smp_wrmsr(MSR_IA32_STAR,  g_bsp_base.star);
    smp_wrmsr(MSR_IA32_LSTAR, g_bsp_base.lstar);
    smp_wrmsr(MSR_IA32_FMASK, g_bsp_base.fmask);

    /* Read-only MTRR comparison vs BSP (log mismatches, never reprogram MTRRs). */
    uint32_t mtrr_diff = smp_compare_ap_mtrrs();
    cpu->mtrr_mismatches = mtrr_diff;
    if (mtrr_diff > 0u) {
        serial_printf("[WARN] SMP: AP cpu=%u apic_id=%u has %u MTRR mismatch(es) vs BSP (not reprogramming).\n",
                      (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id, (unsigned)mtrr_diff);
    }

    /* Initialize this AP's Local APIC (SVR enabled, TPR=0, timer/LINT0 masked, LINT1=NMI). */
    uint32_t live_id = 0xFFFFFFFFu;
    if (apic_init_ap(g_smp_acpi, cpu->acpi_uid, &live_id) != 0) {
        ap_halt_failed(cpu, "LAPIC initialization failed");
    }
    if (live_id != cpu->apic_id) {
        ap_halt_failed(cpu, "live LAPIC ID mismatch");
    }

    /* 1E-3b: Individually calibrate this AP's LAPIC timer against HPET or PIT ch2
     * (never blindly copy BSP's value). Timer stays masked until SMP scheduler starts. */
    uint32_t ap_ticks_ms = 0u;
    const char *ap_calib_src = "NONE";
    if (apic_calibrate_ap_timer(&ap_ticks_ms, &ap_calib_src) != 0 || ap_ticks_ms == 0u) {
        ap_halt_failed(cpu, "AP LAPIC timer calibration failed");
    }
    cpu->lapic_ticks_per_ms = ap_ticks_ms;
    serial_printf("[SMP] AP cpu=%u (apic_id=%u) LAPIC timer calibrated via %s: %u ticks/ms\n",
                  (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id,
                  ap_calib_src, (unsigned)ap_ticks_ms);

    /* Capture live hardware snapshots for selftest parity verification. */
    cpu->snap_cr0   = smp_read_cr0();
    cpu->snap_cr4   = smp_read_cr4();
    cpu->snap_efer  = smp_rdmsr(MSR_IA32_EFER);
    cpu->snap_xcr0  = g_bsp_base.has_xsave ? smp_xgetbv0() : 0ULL;
    cpu->snap_pat   = g_bsp_base.has_pat ? smp_rdmsr(MSR_IA32_PAT) : 0ULL;
    cpu->snap_star  = smp_rdmsr(MSR_IA32_STAR);
    cpu->snap_lstar = smp_rdmsr(MSR_IA32_LSTAR);
    cpu->snap_fmask = smp_rdmsr(MSR_IA32_FMASK);

    /* Publish CPU_ONLINE with release semantics and wait for SMP scheduler activation. */
    __atomic_store_n(&cpu->state, CPU_ONLINE, __ATOMIC_RELEASE);

    for (;;) {
        if (smp_sched_is_enabled()) {
            apic_start_ap_timer(cpu->lapic_ticks_per_ms);
            smp_ap_sched_enter();
        }
        __asm__ volatile("sti\n\thlt" : : : "memory");
        __atomic_fetch_add(&cpu->idle_halts, 1ULL, __ATOMIC_RELAXED);
    }
}

/* Execute Intel MP INIT -> 10 ms -> SIPI -> 200 us -> conditional 2nd SIPI -> 500 ms timeout. */
#define SMP_AP_TIMEOUT_US 500000u

static int smp_run_mp_protocol(uint32_t apic_id, uint8_t sipi_vec,
                               int32_t *entered_flag, int32_t *state_flag) {
    if (apic_send_init_ipi(apic_id) != 0) {
        return -1;
    }
    apic_delay_us(10000u); /* Mandatory 10 ms INIT hold */

    /* 1st SIPI */
    if (apic_send_sipi(apic_id, sipi_vec) != 0) {
        return -1;
    }

    /* Wait 200 us, checking BOTH reported-in flag and claimed attempt_token
     * BEFORE issuing a 2nd SIPI so a fast AP is never restarted. */
    for (uint32_t w = 0; w < 200u; w += 20u) {
        if (__atomic_load_n(entered_flag, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(state_flag, __ATOMIC_ACQUIRE) != CPU_STARTING ||
            __atomic_load_n(&g_tramp_data->attempt_token, __ATOMIC_ACQUIRE) == 0ULL) {
            break;
        }
        apic_delay_us(20u);
    }

    /* Send 2nd SIPI ONLY if AP has not yet claimed the trampoline or reported entry. */
    if (__atomic_load_n(entered_flag, __ATOMIC_ACQUIRE) == 0 &&
        __atomic_load_n(state_flag, __ATOMIC_ACQUIRE) == CPU_STARTING &&
        __atomic_load_n(&g_tramp_data->attempt_token, __ATOMIC_ACQUIRE) != 0ULL) {
        if (apic_send_sipi(apic_id, sipi_vec) != 0) {
            return -1;
        }
    }

    /* Wait up to 500 ms after last SIPI for AP to reach CPU_ONLINE or CPU_FAILED. */
    for (uint32_t waited = 0; waited < SMP_AP_TIMEOUT_US; waited += 100u) {
        int32_t st = __atomic_load_n(state_flag, __ATOMIC_ACQUIRE);
        if (st == CPU_ONLINE) return 0;
        if (st == CPU_FAILED) return -1;
        apic_delay_us(100u);
    }

    return (__atomic_load_n(state_flag, __ATOMIC_ACQUIRE) == CPU_ONLINE) ? 0 : -1;
}

static int smp_start_ap(CpuLocal *cpu) {
    if (!apic_is_x2apic() && cpu->apic_id > 255u) {
        serial_printf("[WARN] SMP: AP cpu=%u apic_id=%u exceeds 8-bit xAPIC destination; marking FAILED.\n",
                      (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id);
        __atomic_store_n(&cpu->state, CPU_FAILED, __ATOMIC_RELEASE);
        return -1;
    }

    /* BSP pre-allocates AP kernel stack + 4 IST stacks (each with an unmapped 4 KiB guard). */
    uintptr_t kguard = 0;
    void *kstack_base = vmm_alloc_guarded_stack(AP_KSTACK_SIZE, &kguard);
    if (!kstack_base) {
        serial_printf("[WARN] SMP: failed to allocate kernel stack for AP cpu=%u; marking FAILED.\n",
                      (unsigned)cpu->cpu_index);
        __atomic_store_n(&cpu->state, CPU_FAILED, __ATOMIC_RELEASE);
        return -1;
    }
    uint64_t kstack_top = (uint64_t)(uintptr_t)kstack_base + AP_KSTACK_SIZE;

    uint64_t ist_ends[4];
    uint64_t ist_guards[4];
    for (int k = 0; k < 4; k++) {
        uintptr_t iguard = 0;
        void *ibase = vmm_alloc_guarded_stack(IST_STACK_SIZE, &iguard);
        if (!ibase) {
            serial_printf("[WARN] SMP: failed to allocate IST%d stack for AP cpu=%u; marking FAILED.\n",
                          k + 1, (unsigned)cpu->cpu_index);
            __atomic_store_n(&cpu->state, CPU_FAILED, __ATOMIC_RELEASE);
            return -1;
        }
        ist_ends[k]   = (uint64_t)(uintptr_t)ibase + IST_STACK_SIZE;
        ist_guards[k] = (uint64_t)iguard;
    }

    cpu_init_gdt_tss(cpu, kstack_top, (uint64_t)kguard, ist_ends, ist_guards);

    /* Prepare unique monotonic attempt token and populate trampoline data block. */
    uint64_t token = ++g_attempt_seq;
    __atomic_store_n(&cpu->expected_token, token, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu->state, CPU_STARTING, __ATOMIC_RELEASE);

    g_tramp_data->stack_top      = kstack_top;
    g_tramp_data->cpu_ptr        = (uint64_t)(uintptr_t)cpu;
    g_tramp_data->target_apic_id = cpu->apic_id;
    __atomic_store_n(&g_tramp_data->attempt_token, token, __ATOMIC_RELEASE);
    __asm__ volatile("mfence" : : : "memory");

    uint8_t sipi_vec = (uint8_t)(g_tramp_phys >> 12);
    int rc = smp_run_mp_protocol(cpu->apic_id, sipi_vec, &cpu->entered, &cpu->state);

    /* Fence off any late wakeup after timeout/completion. */
    uint64_t token_left = __atomic_exchange_n(&g_tramp_data->attempt_token, 0ULL, __ATOMIC_ACQ_REL);
    __atomic_store_n(&cpu->expected_token, 0ULL, __ATOMIC_RELEASE);
    __asm__ volatile("mfence" : : : "memory");

    int32_t final_state   = __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE);
    int32_t final_entered = __atomic_load_n(&cpu->entered, __ATOMIC_ACQUIRE);
    if (rc == 0 && final_state == CPU_ONLINE) {
        return 0;
    }

    __atomic_store_n(&cpu->state, CPU_FAILED, __ATOMIC_RELEASE);
    /* S0.1: Park failed, timed-out, or rejected AP back in hardware wait-for-SIPI
     * via an INIT IPI so a subsequent NMI cannot triple-fault a CPU with no valid IDT. */
    (void)apic_send_init_ipi(cpu->apic_id);
    apic_delay_us(200u);
    serial_printf("[SMP] AP cpu=%u apic_id=%u timed out or failed bringup (state=%d entered=%d token_left=%llu; parked via INIT, marked FAILED).\n",
                  (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id,
                  (int)final_state, (int)final_entered, (unsigned long long)token_left);
    return -1;
}

void smp_init(const AcpiInfo *acpi) {
    g_smp_acpi       = acpi;
    g_online_cap_cnt = 0u;
    g_ipi_pong_en    = 0;

    smp_parse_cmdline(kernel_cmdline(), &g_smp_off_cmd, &g_maxcpus_cmd);

    CpuLocal *bsp = &g_cpus[0];
    bsp->is_bsp    = 1u;
    bsp->cpu_index = 0u;
    bsp->apic_id   = apic_is_active() ? lapic_id() : 0u;
    bsp->acpi_uid  = 0xFFFFFFFFu;
    g_bsp_apic_id  = bsp->apic_id;
    __atomic_store_n(&bsp->state, CPU_ONLINE, __ATOMIC_RELEASE);

    smp_capture_bsp_baseline(bsp);

    if (!apic_is_active() || !acpi || !acpi->valid || !acpi->has_madt) {
        __atomic_store_n(&g_cpu_count, 1u, __ATOMIC_RELEASE);
        serial_printf("[SMP] Uniprocessor mode (APIC inactive or MADT absent): online=1/1 (BSP apic_id=%u)\n",
                      (unsigned)bsp->apic_id);
        return;
    }

    SmpEnumSummary sum;
    smp_enumerate_madt(acpi, bsp->apic_id, g_enum_scratch, SMP_MAX_CPUS, &sum, 1);

    bsp->acpi_uid   = g_enum_scratch[0].acpi_uid;
    bsp->is_x2apic  = g_enum_scratch[0].is_x2apic;
    g_online_cap_cnt = sum.online_capable;

    for (uint32_t i = 1u; i < sum.total; i++) {
        CpuLocal *c = &g_cpus[i];
        memset(c, 0, sizeof(*c));
        c->self      = c;
        c->cpu_index = i;
        c->apic_id   = g_enum_scratch[i].apic_id;
        c->acpi_uid  = g_enum_scratch[i].acpi_uid;
        c->is_bsp    = 0u;
        c->is_x2apic = g_enum_scratch[i].is_x2apic;
        __atomic_store_n(&c->state, g_enum_scratch[i].initial_state, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_cpu_count, sum.total, __ATOMIC_RELEASE);

    serial_printf("[SMP] MADT enumerated: total=%u (BSP apic_id=%u in_madt=%d, enabled_aps=%u, online_capable=%u, disabled=%u, dups=%u) cmdline(smp_off=%d, maxcpus=%u)\n",
                  (unsigned)sum.total, (unsigned)bsp->apic_id, sum.bsp_in_madt,
                  (unsigned)sum.enabled_aps, (unsigned)sum.online_capable,
                  (unsigned)sum.disabled_ignored, (unsigned)sum.dup_ignored,
                  g_smp_off_cmd, (unsigned)g_maxcpus_cmd);

    if (g_smp_off_cmd || g_maxcpus_cmd <= 1u) {
        serial_printf("[SMP] AP bringup skipped by cmdline (%s): online=1/%u\n",
                      g_smp_off_cmd ? "smp=off" : "maxcpus=1", (unsigned)sum.total);
        return;
    }

    if (sum.enabled_aps == 0u) {
        /* Still prepare trampoline if available so selftest timeout hook can run on -smp 1. */
        (void)smp_setup_trampoline();
        serial_printf("[SMP] Bringup complete: online=1/%u (no enabled APs; online_capable=%u failed=0)\n",
                      (unsigned)sum.total, (unsigned)sum.online_capable);
        return;
    }

    if (smp_setup_trampoline() != 0) {
        serial_printf("[SMP] Bringup aborted (trampoline unavailable): online=1/%u\n",
                      (unsigned)sum.total);
        return;
    }

    uint32_t started_online = 1u; /* BSP is already online */
    uint32_t failed = 0u;
    for (uint32_t i = 1u; i < sum.total; i++) {
        CpuLocal *c = &g_cpus[i];
        int32_t st = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE);
        if (st != CPU_OFFLINE) continue; /* Never start CPU_ONLINE_CAPABLE entries */
        if (started_online >= g_maxcpus_cmd) break;

        if (smp_start_ap(c) == 0) {
            started_online++;
            serial_printf("[SMP] AP online: cpu=%u apic_id=%u uid=%u stack=%p ist2=%p mtrr_diff=%u\n",
                          (unsigned)c->cpu_index, (unsigned)c->apic_id,
                          (unsigned)c->acpi_uid, (void *)(uintptr_t)c->kstack_top,
                          (void *)(uintptr_t)c->ist_tops[1], (unsigned)c->mtrr_mismatches);
        } else {
            failed++;
        }
    }

    serial_printf("[SMP] Bringup complete: online=%u/%u (mode=%s, tramp_phys=0x%llX, online_capable=%u, failed=%u)\n",
                  (unsigned)cpu_count_online(), (unsigned)sum.total,
                  apic_is_x2apic() ? "x2APIC" : "xAPIC",
                  (unsigned long long)g_tramp_phys,
                  (unsigned)sum.online_capable, (unsigned)failed);
}

int      smp_is_disabled_by_cmdline(void) { return g_smp_off_cmd; }
uint32_t smp_maxcpus_limit(void)          { return g_maxcpus_cmd; }
uint32_t smp_online_capable_count(void)   { return g_online_cap_cnt; }
uint64_t smp_trampoline_phys(void)        { return g_tramp_phys; }
uint64_t smp_trampoline_pml4_phys(void)   { return g_tramp_pml4_phys; }

uint32_t smp_failed_count(void) {
    uint32_t n = cpu_count_total();
    uint32_t failed = 0u;
    for (uint32_t i = 0; i < n; i++) {
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) == CPU_FAILED) {
            failed++;
        }
    }
    return failed;
}

uint64_t smp_online_mask(void) {
    uint32_t n = cpu_count_total();
    if (n > SMP_MAX_CPUS) n = SMP_MAX_CPUS;
    uint64_t mask = 0ULL;
    for (uint32_t i = 0; i < n; i++) {
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) == CPU_ONLINE) {
            mask |= (1ULL << i);
        }
    }
    return mask;
}

int smp_send_ipi_mask(uint64_t cpu_mask, uint8_t vector) {
    uint32_t n = cpu_count_total();
    if (n > SMP_MAX_CPUS) n = SMP_MAX_CPUS;
    CpuLocal *self = this_cpu();
    uint32_t self_idx = (self && self->self == self) ? self->cpu_index : 0xFFFFFFFFu;
    int rc = 0;
    for (uint32_t i = 0; i < n; i++) {
        if ((cpu_mask & (1ULL << i)) == 0ULL) continue;
        if (i == self_idx) continue;
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
        if (apic_send_ipi(g_cpus[i].apic_id, vector) != 0) {
            rc = -1;
        }
    }
    return rc;
}

int smp_send_ipi_online_others(uint8_t vector) {
    return smp_send_ipi_mask(smp_online_mask(), vector);
}

int smp_send_nmi_mask(uint64_t cpu_mask) {
    uint32_t n = cpu_count_total();
    if (n > SMP_MAX_CPUS) n = SMP_MAX_CPUS;
    CpuLocal *self = this_cpu();
    uint32_t self_idx = (self && self->self == self) ? self->cpu_index : 0xFFFFFFFFu;
    int rc = 0;
    for (uint32_t i = 0; i < n; i++) {
        if ((cpu_mask & (1ULL << i)) == 0ULL) continue;
        if (i == self_idx) continue;
        if (__atomic_load_n(&g_cpus[i].state, __ATOMIC_ACQUIRE) != CPU_ONLINE) continue;
        if (apic_send_nmi_ipi(g_cpus[i].apic_id) != 0) {
            rc = -1;
        }
    }
    return rc;
}

void smp_set_ipi_pong_enabled(int enabled) {
    __atomic_store_n(&g_ipi_pong_en, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void ipi_ping_c_handler(void) {
    irq_enter();
    CpuLocal *cpu = this_cpu();
    int reply_to_bsp = 0;
    if (cpu && cpu->self == cpu) {
        __atomic_add_fetch(&cpu->ipi_ping_count, 1ULL, __ATOMIC_RELEASE);
        if (!cpu->is_bsp && __atomic_load_n(&g_ipi_pong_en, __ATOMIC_ACQUIRE) != 0) {
            reply_to_bsp = 1;
        }
    }
    /* Clear ISR while IF=0 (interrupt gate), then reply to BSP if requested. */
    lapic_eoi();
#ifdef DIMON_SELFTEST
    if (cpu && cpu->self == cpu && !cpu->is_bsp) {
        uint32_t ptarget = __atomic_load_n(&g_selftest_panic_cpu, __ATOMIC_ACQUIRE);
        if (ptarget != 0u && cpu->cpu_index == ptarget) {
            kernel_panic("selftest panic_smp triggered on AP cpu=%u apic_id=%u",
                         (unsigned)cpu->cpu_index, (unsigned)cpu->apic_id);
        }
        uint64_t bmask = __atomic_load_n(&g_selftest_busy_mask, __ATOMIC_ACQUIRE);
        if ((bmask & (1ULL << cpu->cpu_index)) != 0ULL) {
            __atomic_add_fetch(&g_selftest_busy_entered, 1u, __ATOMIC_RELEASE);
            for (uint64_t k = 0; ; k++) {
                __atomic_store_n(&cpu->idle_halts, k, __ATOMIC_RELAXED);
                __asm__ volatile("pause" : : : "memory");
            }
        }
    }
#endif
    if (reply_to_bsp) {
        (void)apic_send_ipi(g_bsp_apic_id, APIC_VEC_IPI_PING);
    }
    irq_exit();
}

void ipi_tlb_c_handler(void) {
    irq_enter();
    CpuLocal *cpu = this_cpu();
    if (cpu && cpu->self == cpu) {
        __atomic_add_fetch(&cpu->ipi_tlb_count, 1ULL, __ATOMIC_RELEASE);
    }
    /* Service any pending cross-CPU TLB shootdown request before EOI. */
    vmm_tlb_poll_local();
    lapic_eoi();
    irq_exit();
}

void ipi_resched_c_handler(void) {
    irq_enter();
    CpuLocal *cpu = this_cpu();
    if (cpu && cpu->self == cpu) {
        __atomic_add_fetch(&cpu->ipi_resched_count, 1ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu->need_resched, 1, __ATOMIC_RELEASE);
    }
    lapic_eoi();
    irq_exit();
    sched_resched_from_irq();
}

#ifdef DIMON_SELFTEST
int smp_test_unresponsive_ap(uint32_t fake_apic_id, uint64_t *out_elapsed_us) {
    if (!apic_is_active()) return -1;
    if (smp_setup_trampoline() != 0) return -1;

    /* Ensure fake_apic_id does not collide with any real enumerated CPU. */
    uint32_t n = cpu_count_total();
    for (uint32_t i = 0; i < n; i++) {
        if (g_cpus[i].apic_id == fake_apic_id) return -1;
    }

    int32_t fake_entered = 0;
    int32_t fake_state   = CPU_STARTING;
    uint64_t token = ++g_attempt_seq;

    g_tramp_data->stack_top      = 0ULL;
    g_tramp_data->cpu_ptr        = 0ULL;
    g_tramp_data->target_apic_id = fake_apic_id;
    __atomic_store_n(&g_tramp_data->attempt_token, token, __ATOMIC_RELEASE);
    __asm__ volatile("mfence" : : : "memory");

    uint8_t sipi_vec = (uint8_t)(g_tramp_phys >> 12);
    int rc = smp_run_mp_protocol(fake_apic_id, sipi_vec, &fake_entered, &fake_state);

    __atomic_store_n(&g_tramp_data->attempt_token, 0ULL, __ATOMIC_RELEASE);
    __asm__ volatile("mfence" : : : "memory");
    if (rc != 0) {
        (void)apic_send_init_ipi(fake_apic_id);
        apic_delay_us(200u);
    }

    if (out_elapsed_us) *out_elapsed_us = 10000ULL + (uint64_t)SMP_AP_TIMEOUT_US;
    if (rc == 0) {
        return CPU_ONLINE; /* Unexpected! */
    }
    return CPU_FAILED;
}
#endif
