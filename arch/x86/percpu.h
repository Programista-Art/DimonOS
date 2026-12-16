#ifndef DIMON_ARCH_X86_PERCPU_H
#define DIMON_ARCH_X86_PERCPU_H

#include <stdint.h>
#include <stddef.h>
#include "../../lock.h"

#define SMP_MAX_CPUS      64u
#define IST_STACK_SIZE    16384u
#define AP_KSTACK_SIZE    16384u
#ifdef DIMON_SELFTEST
#define LOCKDEP_MAX_DEPTH 16u
typedef struct {
    const void *lock_ptr;
    const char *name;
    uint16_t    rank;
    uint16_t    sub_rank;
    uint32_t    pad;
    uint64_t    acquire_rip;
} HeldLockEntry;
#endif

/* 64-bit Task State Segment (104 bytes). */
struct tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

_Static_assert(sizeof(struct tss64) == 104, "tss64 must be 104 bytes");

typedef enum {
    CPU_OFFLINE        = 0,
    CPU_ONLINE_CAPABLE = 1, /* MADT flags bit 1 only (ACPI 6.3+): recorded, not started */
    CPU_STARTING       = 2, /* INIT-SIPI-SIPI in progress */
    CPU_ONLINE         = 3, /* Reported in, parity verified, running/idling */
    CPU_FAILED         = 4  /* Timed out, feature mismatch, or unaddressable */
} CpuState;

typedef struct {
    SpinLock lock;       /* LOCK_RANK_RUNQ (sub_rank = cpu_index; double-lock a < b) */
    void    *head;       /* FIFO head (Thread *) */
    void    *tail;       /* FIFO tail (Thread *) */
    uint32_t count;      /* Number of TH_READY threads queued here (excluding running/idle) */
    uint32_t pad;
} CpuRunQueue;

typedef struct CpuLocal {
    /* Fixed assembly-visible header (verified by _Static_assert below). */
    struct CpuLocal *self;           /* offset  0: self pointer (%gs:0 for this_cpu()) */
    uint64_t         kernel_rsp;     /* offset  8: current thread Ring 0 RSP (%gs:8) */
    uint64_t         user_rsp;       /* offset 16: scratch user RSP on syscall (%gs:16) */

    uint32_t         cpu_index;      /* 0 = BSP, 1..SMP_MAX_CPUS-1 = APs */
    uint32_t         apic_id;        /* Hardware LAPIC / x2APIC ID */
    uint32_t         acpi_uid;       /* ACPI Processor UID from MADT */
    int32_t          state;          /* CpuState (accessed atomically) */
    int32_t          entered;        /* Set atomically on AP C entry (suppresses 2nd SIPI) */
    uint8_t          is_bsp;
    uint8_t          is_x2apic;      /* MADT entry was Type 9 (x2APIC) */
    uint8_t          nmi_gs_ok;      /* Set on NMI when this_cpu() == this_cpu()->self */
    uint8_t          stop_ack;       /* S0.6: set to 1 when stopped by panic NMI IPI */

    /* S0.5 & 1E-3 per-CPU execution context depth counters. */
    int32_t          nmi_depth;
    int32_t          preempt_count;
    int32_t          irq_depth;
    int32_t          pad_ctx;

    uint64_t         expected_token; /* Monotonic bringup token for late-AP rejection */
    void            *current_thread; /* Active Thread * executing on this CPU */
    void            *idle_thread;    /* Dedicated per-CPU idle Thread * (never on any runqueue) */
    void            *pending_migrate;/* Deferred affinity migration completed post-switch */

    /* 1E-3b per-CPU SMP scheduler state & runqueue. */
    CpuRunQueue      rq;
    int32_t          slice;          /* Current quantum ticks consumed on this CPU */
    int32_t          need_resched;   /* Set by remote reschedule IPI or tick quantum expiry */
    int32_t          sched_online;   /* Set to 1 once AP enters SMP scheduler & starts timer */
    uint32_t         lapic_ticks_per_ms; /* Individually calibrated per-CPU LAPIC timer ticks/ms */
    uint64_t         timer_ticks;    /* Per-CPU 1000 Hz LAPIC timer interrupts received */
    uint64_t         sched_runs;     /* Count of non-idle thread dispatches on this CPU */
    uint64_t         user_runs;      /* Count of Ring 3 user process dispatches on this CPU */

    /* Owned stack metadata (guard pages are unmapped 4 KiB pages below each stack). */
    uint64_t         kstack_top;
    uint64_t         kstack_guard;
    uint64_t         ist_tops[4];    /* IST1=#DF, IST2=NMI, IST3=#DB, IST4=#MC */
    uint64_t         ist_guards[4];
    struct tss64    *tss;            /* Points to &this->tss_storage */

    /* Per-CPU event counters (updated atomically). */
    uint64_t         idle_halts;
    uint64_t         ipi_ping_count;
    uint64_t         ipi_tlb_count;
    uint64_t         ipi_resched_count;
    uint64_t         nmi_count;
    uint64_t         nmi_nest_violations; /* S0.5: non-zero if NMI ever nested on IST2 */
    uint64_t         nmi_last_rip;
    uint64_t         nmi_last_cs;

#ifdef DIMON_SELFTEST
    /* Per-CPU held spinlock stack for lock-rank validation and panic reports. */
    HeldLockEntry    held_locks[LOCKDEP_MAX_DEPTH];
    uint32_t         held_lock_depth;
    uint32_t         pad_lockdep;
#endif

    /* Control-register / MSR snapshots captured after CPU bringup for parity tests. */
    uint64_t         snap_cr0;
    uint64_t         snap_cr4;
    uint64_t         snap_efer;
    uint64_t         snap_xcr0;
    uint64_t         snap_pat;
    uint64_t         snap_star;
    uint64_t         snap_lstar;
    uint64_t         snap_fmask;
    uint32_t         mtrr_mismatches;
    uint32_t         pad1;

    /* Per-CPU GDT (identical selectors 0x08..0x28 on every CPU) and 64-bit TSS. */
    uint64_t         gdt[7] __attribute__((aligned(16)));
    struct tss64     tss_storage __attribute__((aligned(16)));
} __attribute__((aligned(64))) CpuLocal;

_Static_assert(offsetof(CpuLocal, self) == 0, "CpuLocal.self must be at offset 0");
_Static_assert(offsetof(CpuLocal, kernel_rsp) == 8, "CpuLocal.kernel_rsp must be at offset 8");
_Static_assert(offsetof(CpuLocal, user_rsp) == 16, "CpuLocal.user_rsp must be at offset 16");

static inline CpuLocal *this_cpu(void) {
    CpuLocal *cpu;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

extern CpuLocal g_cpus[SMP_MAX_CPUS];

CpuLocal *cpu_by_index(uint32_t idx);
uint32_t  cpu_count_total(void);
uint32_t  cpu_count_online(void);

/* Populate a CpuLocal's GDT, 64-bit TSS, and IST top metadata slots (BSP or AP). */
void cpu_init_gdt_tss(CpuLocal *cpu, uint64_t kstack_top, uint64_t kstack_guard,
                      const uint64_t ist_ends[4], const uint64_t ist_guards[4]);

/* Load per-CPU GDT, reload segments (CS=0x08, DS..SS=0x10), load TSS (TR=0x28),
 * and program IA32_GS_BASE = cpu, IA32_KERNEL_GS_BASE = 0. */
void cpu_load_gdt_tss_gs(CpuLocal *cpu);

/* Load the shared 64-bit kernel IDT on the executing CPU. */
void idt_load_shared(void);

/* S0.6: SMP-safe kernel panic (stops all other online CPUs via directed NMI IPIs,
 * prints once, draws panic screen once, and halts forever). */
void kernel_panic(const char *fmt, ...) __attribute__((noreturn));

#endif /* DIMON_ARCH_X86_PERCPU_H */
