#ifndef DIMON_ARCH_X86_SMP_H
#define DIMON_ARCH_X86_SMP_H

#include <stdint.h>
#include "acpi.h"
#include "percpu.h"

typedef struct {
    uint32_t apic_id;
    uint32_t acpi_uid;
    int32_t  initial_state; /* CPU_ONLINE (BSP), CPU_OFFLINE (candidate), CPU_ONLINE_CAPABLE */
    uint8_t  is_bsp;
    uint8_t  is_x2apic;
} SmpEnumCpu;

typedef struct {
    uint32_t total;            /* Entries written to out[] (slot 0 is always live BSP) */
    uint32_t enabled_aps;      /* Non-BSP enabled startup candidates */
    uint32_t online_capable;   /* Online-capable-only entries (recorded, never started) */
    uint32_t disabled_ignored; /* Entries with flags & 3 == 0 ignored */
    uint32_t dup_ignored;      /* Duplicate APIC ID entries ignored */
    int      bsp_in_madt;      /* 1 if live BSP APIC ID appeared in MADT, 0 if missing */
} SmpEnumSummary;

/* Pure MADT CPU enumeration helper (used by live smp_init and hostile selftests). */
void smp_enumerate_madt(const AcpiInfo *acpi, uint32_t bsp_apic_id,
                        SmpEnumCpu *out, uint32_t max_out,
                        SmpEnumSummary *summary, int verbose);

/* Parse release SMP cmdline overrides: smp=off and maxcpus=N (N >= 1). */
void smp_parse_cmdline(const char *cmdline, int *out_smp_off, uint32_t *out_maxcpus);

/* Initialize SMP bringup on the BSP: enumerate MADT CPUs, honor smp=off/maxcpus=N,
 * copy the real-mode trampoline, allocate per-AP guarded stacks/GDT/TSS, and bring
 * each enabled AP online via Intel MP INIT-SIPI-SIPI. Safe to call with acpi=NULL
 * (PIC fallback: records BSP-only, 1 CPU online). */
void smp_init(const AcpiInfo *acpi);

/* Query BSP-captured parity baseline and runtime SMP summary counters. */
int      smp_is_disabled_by_cmdline(void);
uint32_t smp_maxcpus_limit(void);
uint32_t smp_online_capable_count(void);
uint32_t smp_failed_count(void);
uint64_t smp_trampoline_phys(void);
uint64_t smp_trampoline_pml4_phys(void);

/* Directed cpumask-based IPI and NMI helpers (S0.2: never broadcast shorthand). */
uint64_t smp_online_mask(void);
int      smp_send_ipi_mask(uint64_t cpu_mask, uint8_t vector);
int      smp_send_ipi_online_others(uint8_t vector);
int      smp_send_nmi_mask(uint64_t cpu_mask);

/* Enable/disable automatic pong reply to BSP when APs receive APIC_VEC_IPI_PING. */
void smp_set_ipi_pong_enabled(int enabled);

/* IPI C handlers invoked from arch/x86/boot.S stubs. */
void ipi_ping_c_handler(void);
void ipi_tlb_c_handler(void);
void ipi_resched_c_handler(void);

/* 1E-3b: SMP scheduler handoff callbacks (implemented in arch/x86/kernel.c). */
int  smp_sched_is_enabled(void);
void smp_ap_sched_enter(void) __attribute__((noreturn));
void sched_resched_from_irq(void);

#ifdef DIMON_SELFTEST
/* Selftest hook: run the real INIT-SIPI-SIPI timeout path targeting a non-existent
 * APIC ID and return the resulting CpuState (expected: CPU_FAILED) without hanging. */
int smp_test_unresponsive_ap(uint32_t fake_apic_id, uint64_t *out_elapsed_us);
/* S0.1 selftest hook: force the given AP cpu_index to fail parity check so BSP
 * parks it back into wait-for-SIPI via INIT. */
void smp_set_selftest_fail_ap(int cpu_idx);
/* S0.6 selftest hook: trigger kernel_panic() on target_cpu while busy_mask APs spin. */
void smp_trigger_selftest_panic(uint32_t target_cpu, uint64_t busy_mask);
uint32_t smp_selftest_busy_entered(void);
#endif

#endif /* DIMON_ARCH_X86_SMP_H */
