#include "../../lock.h"
#include "io.h"
#include "percpu.h"
#include "apic.h"

extern void serial_printf(const char *fmt, ...);

static int g_percpu_gs_ready = 0;

void lock_mark_percpu_ready(void) {
    atomic_store_release(&g_percpu_gs_ready, 1);
}

static inline CpuLocal *lock_safe_this_cpu(void) {
    if (!atomic_load_acquire(&g_percpu_gs_ready)) return NULL;
    CpuLocal *cpu = this_cpu();
    if (!cpu || cpu->self != cpu) return NULL;
    return cpu;
}

#ifdef DIMON_SELFTEST
static int      g_lockdep_expect_violation  = 0;
static uint32_t g_lockdep_violations_caught = 0u;

void lockdep_expect_violation(int enable) {
    atomic_store_release(&g_lockdep_expect_violation, enable ? 1 : 0);
}

uint32_t lockdep_violations_caught(void) {
    return atomic_load_acquire(&g_lockdep_violations_caught);
}

void lockdep_reset_violations(void) {
    atomic_store_release(&g_lockdep_violations_caught, 0u);
}

static void lockdep_report_violation(const char *msg, const char *a, uint16_t ar,
                                     const char *b, uint16_t br, uint32_t cpu_idx, uint64_t rip) {
    if (atomic_load_acquire(&g_lockdep_expect_violation) != 0) {
        atomic_fetch_add_acq_rel(&g_lockdep_violations_caught, 1u);
        return;
    }
    kernel_panic("lockdep %s on cpu=%u at 0x%llX: %s(rank=%u) vs %s(rank=%u)",
                 msg, (unsigned)cpu_idx, (unsigned long long)rip,
                 a ? a : "?", (unsigned)ar, b ? b : "?", (unsigned)br);
}

void lockdep_mutex_rank_violation(const char *held_name, uint16_t held_rank,
                                  const char *acq_name, uint16_t acq_rank,
                                  uint64_t acq_rip) {
    CpuLocal *cpu = lock_safe_this_cpu();
    lockdep_report_violation("mutex rank order violation",
                             held_name, held_rank, acq_name, acq_rank,
                             cpu ? cpu->cpu_index : 0u, acq_rip);
}

static void lockdep_spin_check(CpuLocal *cpu, const SpinLock *lk, uint64_t rip) {
    if (!cpu || kernel_panic_is_active()) return;

    /* 1. Detect recursive acquire on the same CPU. */
    if (atomic_load_relaxed(&lk->owner_cpu) == cpu->cpu_index) {
        lockdep_report_violation("recursive spinlock acquire",
                                 lk->name, lk->rank, lk->name, lk->rank,
                                 cpu->cpu_index, rip);
        return;
    }

    /* 2. Enforce strictly increasing rank (equal rank allowed ONLY for LOCK_RANK_RUNQ
     *    with strictly increasing sub_rank = cpu_index). */
    uint32_t d = cpu->held_lock_depth;
    if (d > 0u) {
        const HeldLockEntry *top = &cpu->held_locks[d - 1u];
        int ok = (lk->rank > top->rank) ||
                 (lk->rank == LOCK_RANK_RUNQ && top->rank == LOCK_RANK_RUNQ &&
                  lk->sub_rank > top->sub_rank);
        if (!ok) {
            lockdep_report_violation("rank order violation",
                                     top->name, top->rank, lk->name, lk->rank,
                                     cpu->cpu_index, rip);
        }
    }
}

static void lockdep_spin_push(CpuLocal *cpu, const SpinLock *lk, uint64_t rip) {
    if (!cpu || kernel_panic_is_active()) return;
    uint32_t d = cpu->held_lock_depth;
    if (d >= LOCKDEP_MAX_DEPTH) {
        kernel_panic("lockdep held-lock stack overflow (>%u) on cpu=%u acquiring %s",
                     (unsigned)LOCKDEP_MAX_DEPTH, (unsigned)cpu->cpu_index,
                     lk->name ? lk->name : "?");
    }
    cpu->held_locks[d].lock_ptr    = lk;
    cpu->held_locks[d].name        = lk->name ? lk->name : "?";
    cpu->held_locks[d].rank        = lk->rank;
    cpu->held_locks[d].sub_rank    = lk->sub_rank;
    cpu->held_locks[d].pad         = 0u;
    cpu->held_locks[d].acquire_rip = rip;
    cpu->held_lock_depth           = d + 1u;
}

static void lockdep_spin_pop(CpuLocal *cpu, const SpinLock *lk, uint64_t rip) {
    if (!cpu || kernel_panic_is_active()) return;
    uint32_t owner = atomic_load_relaxed(&lk->owner_cpu);
    if (owner != cpu->cpu_index) {
        lockdep_report_violation("non-owner spinlock unlock",
                                 lk->name, lk->rank, "owner_mismatch", (uint16_t)owner,
                                 cpu->cpu_index, rip);
        return;
    }
    uint32_t d = cpu->held_lock_depth;
    for (uint32_t i = d; i > 0u; i--) {
        if (cpu->held_locks[i - 1u].lock_ptr == lk) {
            for (uint32_t j = i; j < d; j++) {
                cpu->held_locks[j - 1u] = cpu->held_locks[j];
            }
            cpu->held_lock_depth = d - 1u;
            return;
        }
    }
    lockdep_report_violation("unlock of untracked spinlock",
                             lk->name, lk->rank, "stack_missing", 0u,
                             cpu->cpu_index, rip);
}
#endif /* DIMON_SELFTEST */

void spin_lock_init(SpinLock *lk, uint16_t rank, uint16_t sub_rank, const char *name) {
    if (!lk) return;
    lk->next_ticket = 0u;
    lk->now_serving = 0u;
    lk->rank        = rank;
    lk->sub_rank    = sub_rank;
    lk->name        = name;
#ifdef DIMON_SELFTEST
    lk->owner_cpu   = LOCK_NO_OWNER;
    lk->acquire_rip = 0ULL;
    lk->acquires    = 0ULL;
    lk->contentions = 0ULL;
#endif
}

static void spin_lock_internal(SpinLock *lk, uint64_t rip, int poll_tlb) {
    /* Increment preempt_count with IRQs briefly masked so a thread calling
     * spin_lock() with IF=1 cannot migrate between reading this_cpu() and
     * bumping preempt_count. Once preempt_count > 0, CPU affinity is pinned. */
    uintptr_t pre_fl = irq_save();
    CpuLocal *cpu = lock_safe_this_cpu();
    if (cpu) {
        cpu->preempt_count++;
        __asm__ volatile("" : : : "memory");
    }
    irq_restore(pre_fl);

#ifdef DIMON_SELFTEST
    if (cpu && !kernel_panic_is_active()) {
        int rec = (atomic_load_relaxed(&lk->owner_cpu) == cpu->cpu_index);
        lockdep_spin_check(cpu, lk, rip);
        if (rec && atomic_load_acquire(&g_lockdep_expect_violation) != 0) {
            /* Selftest intentionally probed recursive acquire: do not deadlock. */
            if (cpu->preempt_count > 0) cpu->preempt_count--;
            return;
        }
    }
#endif

    uint32_t my_ticket = atomic_fetch_add_relaxed(&lk->next_ticket, 1u);
    if (atomic_load_acquire(&lk->now_serving) != my_ticket) {
#ifdef DIMON_SELFTEST
        atomic_fetch_add_relaxed(&lk->contentions, 1ULL);
#endif
        uint64_t t0 = apic_time_stamp();
        uint32_t spins = 0u;
#ifndef DIMON_SELFTEST
        int warned = 0;
#endif
        while (atomic_load_acquire(&lk->now_serving) != my_ticket) {
            if (poll_tlb) {
                vmm_tlb_poll_local();
            }
            cpu_relax();
            if ((++spins & 1023u) == 0u && t0 != 0ULL && !kernel_panic_is_active()) {
                uint64_t elapsed = apic_elapsed_us(t0);
                if (elapsed >= 5000000ULL) {
#ifdef DIMON_SELFTEST
                    uint32_t hcpu = atomic_load_relaxed(&lk->owner_cpu);
                    uint64_t hrip = atomic_load_relaxed(&lk->acquire_rip);
                    kernel_panic("spinlock watchdog (>5s) on %s(rank=%u): waiter cpu=%u rip=0x%llX ticket=%u serving=%u, holder cpu=%u rip=0x%llX",
                                 lk->name ? lk->name : "?", (unsigned)lk->rank,
                                 cpu ? (unsigned)cpu->cpu_index : 0u, (unsigned long long)rip,
                                 (unsigned)my_ticket, (unsigned)atomic_load_relaxed(&lk->now_serving),
                                 (unsigned)hcpu, (unsigned long long)hrip);
#else
                    if (!warned && lk->rank != LOCK_RANK_SERIAL) {
                        warned = 1;
                        serial_printf("[WARN] spinlock watchdog (>5s) on %s (waiter cpu=%u ticket=%u serving=%u)\n",
                                      lk->name ? lk->name : "?",
                                      cpu ? (unsigned)cpu->cpu_index : 0u,
                                      (unsigned)my_ticket, (unsigned)atomic_load_relaxed(&lk->now_serving));
                    }
                    t0 = apic_time_stamp();
#endif
                }
            }
        }
    }

#ifdef DIMON_SELFTEST
    atomic_store_relaxed(&lk->owner_cpu, cpu ? cpu->cpu_index : 0u);
    atomic_store_relaxed(&lk->acquire_rip, rip);
    lk->acquires++;
    lockdep_spin_push(cpu, lk, rip);
#else
    (void)rip;
#endif
}

static inline void lock_maybe_preempt(void) {
    uint64_t rflags = 0;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags));
    if ((rflags & 0x200ULL) == 0ULL) return;
    if (kernel_panic_is_active()) return;
    CpuLocal *cpu = lock_safe_this_cpu();
    if (!cpu) return;
    if (cpu->preempt_count != 0 || cpu->irq_depth != 0 || cpu->nmi_depth != 0) return;
    if (atomic_load_acquire(&cpu->need_resched) == 0) return;
    sched_preempt_schedule();
}

static int spin_trylock_internal(SpinLock *lk, uint64_t rip, int *out_dropped_zero) {
    if (out_dropped_zero) *out_dropped_zero = 0;
    uintptr_t pre_fl = irq_save();
    CpuLocal *cpu = lock_safe_this_cpu();
    if (cpu) {
        cpu->preempt_count++;
        __asm__ volatile("" : : : "memory");
    }
    irq_restore(pre_fl);

    uint32_t serving = atomic_load_acquire(&lk->now_serving);
    uint32_t expected = serving;
    if (!atomic_cmpxchg_acq_rel(&lk->next_ticket, &expected, serving + 1u)) {
        if (cpu && cpu->preempt_count > 0) {
            __asm__ volatile("" : : : "memory");
            int32_t new_cnt = cpu->preempt_count - 1;
            cpu->preempt_count = new_cnt;
            __asm__ volatile("" : : : "memory");
            if (new_cnt == 0 && out_dropped_zero) {
                *out_dropped_zero = 1;
            }
        }
        return 0;
    }

#ifdef DIMON_SELFTEST
    lockdep_spin_check(cpu, lk, rip);
    atomic_store_relaxed(&lk->owner_cpu, cpu ? cpu->cpu_index : 0u);
    atomic_store_relaxed(&lk->acquire_rip, rip);
    lk->acquires++;
    lockdep_spin_push(cpu, lk, rip);
#else
    (void)rip;
#endif
    return 1;
}

static int spin_unlock_internal(SpinLock *lk, uint64_t rip) {
    CpuLocal *cpu = lock_safe_this_cpu();
#ifdef DIMON_SELFTEST
    lockdep_spin_pop(cpu, lk, rip);
    atomic_store_relaxed(&lk->owner_cpu, LOCK_NO_OWNER);
    atomic_store_relaxed(&lk->acquire_rip, 0ULL);
#else
    (void)rip;
#endif
    uint32_t next_serve = atomic_load_relaxed(&lk->now_serving) + 1u;
    atomic_store_release(&lk->now_serving, next_serve);

    int dropped_zero = 0;
    if (cpu) {
        __asm__ volatile("" : : : "memory");
        if (cpu->preempt_count > 0) {
            int32_t new_cnt = cpu->preempt_count - 1;
            cpu->preempt_count = new_cnt;
            __asm__ volatile("" : : : "memory");
            if (new_cnt == 0) {
                dropped_zero = 1;
            }
        }
#ifdef DIMON_SELFTEST
        else if (!kernel_panic_is_active()) {
            kernel_panic("preempt_count underflow on spin_unlock(%s) cpu=%u",
                         lk->name ? lk->name : "?", (unsigned)cpu->cpu_index);
        }
#endif
    }
    return dropped_zero;
}

void spin_lock(SpinLock *lk) {
    uint64_t rflags = 0;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags));
    int poll_tlb = ((rflags & 0x200ULL) == 0ULL);
    spin_lock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0), poll_tlb);
}

void spin_unlock(SpinLock *lk) {
    if (spin_unlock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0))) {
        lock_maybe_preempt();
    }
}

uintptr_t spin_lock_irqsave(SpinLock *lk) {
    uintptr_t flags = irq_save();
    spin_lock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0), 1);
    return flags;
}

void spin_unlock_irqrestore(SpinLock *lk, uintptr_t flags) {
    int zero = spin_unlock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0));
    irq_restore(flags);
    if (zero && (flags & 0x200ULL) != 0ULL) {
        lock_maybe_preempt();
    }
}

int spin_trylock(SpinLock *lk) {
    int zero = 0;
    int ok = spin_trylock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0), &zero);
    if (!ok && zero) {
        lock_maybe_preempt();
    }
    return ok;
}

int spin_trylock_irqsave(SpinLock *lk, uintptr_t *out_flags) {
    uintptr_t flags = irq_save();
    int zero = 0;
    if (spin_trylock_internal(lk, (uint64_t)(uintptr_t)__builtin_return_address(0), &zero)) {
        if (out_flags) *out_flags = flags;
        return 1;
    }
    irq_restore(flags);
    if (zero && (flags & 0x200ULL) != 0ULL) {
        lock_maybe_preempt();
    }
    return 0;
}

void spin_force_unlock_for_panic(SpinLock *lk) {
    if (!lk) return;
    atomic_store_release(&lk->now_serving, atomic_load_relaxed(&lk->next_ticket));
#ifdef DIMON_SELFTEST
    atomic_store_relaxed(&lk->owner_cpu, LOCK_NO_OWNER);
    atomic_store_relaxed(&lk->acquire_rip, 0ULL);
#endif
}

/* --- Preemption and Interrupt Context Depth --- */

void preempt_disable(void) {
    uintptr_t fl = irq_save();
    CpuLocal *cpu = lock_safe_this_cpu();
    if (cpu) {
        cpu->preempt_count++;
        __asm__ volatile("" : : : "memory");
    }
    irq_restore(fl);
}

void preempt_enable(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    int zero = 0;
    if (cpu) {
        __asm__ volatile("" : : : "memory");
        if (cpu->preempt_count > 0) {
            int32_t new_cnt = cpu->preempt_count - 1;
            cpu->preempt_count = new_cnt;
            __asm__ volatile("" : : : "memory");
            if (new_cnt == 0) {
                zero = 1;
            }
        }
#ifdef DIMON_SELFTEST
        else if (!kernel_panic_is_active()) {
            kernel_panic("preempt_count underflow in preempt_enable on cpu=%u",
                         (unsigned)cpu->cpu_index);
        }
#endif
    }
    if (zero) {
        lock_maybe_preempt();
    }
}

void irq_enter(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    if (cpu) {
        cpu->irq_depth++;
        __asm__ volatile("" : : : "memory");
    }
}

void irq_exit(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    if (cpu) {
        __asm__ volatile("" : : : "memory");
        if (cpu->irq_depth > 0) {
            cpu->irq_depth--;
        }
#ifdef DIMON_SELFTEST
        else if (!kernel_panic_is_active()) {
            kernel_panic("irq_depth underflow in irq_exit on cpu=%u",
                         (unsigned)cpu->cpu_index);
        }
#endif
    }
}

int preempt_count_get(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    return cpu ? (int)cpu->preempt_count : 0;
}

int irq_depth_get(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    return cpu ? (int)cpu->irq_depth : 0;
}

void assert_can_sleep(const char *where) {
    if (kernel_panic_is_active()) return;
    CpuLocal *cpu = lock_safe_this_cpu();
    if (!cpu) return;
    uint64_t rflags = 0;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags));
    int bad_preempt = (cpu->preempt_count != 0);
    int bad_irq     = (cpu->irq_depth != 0);
    int bad_if      = ((rflags & 0x200ULL) == 0ULL);
    if (!bad_preempt && !bad_irq && !bad_if) return;

#ifdef DIMON_SELFTEST
    if (atomic_load_acquire(&g_lockdep_expect_violation) != 0) {
        atomic_fetch_add_acq_rel(&g_lockdep_violations_caught, 1u);
        return;
    }
    kernel_panic("illegal sleep in %s on cpu=%u (preempt_count=%d irq_depth=%d IF=%d)",
                 where ? where : "?", (unsigned)cpu->cpu_index,
                 (int)cpu->preempt_count, (int)cpu->irq_depth, bad_if ? 0 : 1);
#else
    serial_printf("[ERROR] illegal sleep in %s on cpu=%u (preempt_count=%d irq_depth=%d IF=%d)\n",
                  where ? where : "?", (unsigned)cpu->cpu_index,
                  (int)cpu->preempt_count, (int)cpu->irq_depth, bad_if ? 0 : 1);
#endif
}

/* --- Sleeping Mutex (FIFO Wait Queue + Direct Handoff) --- */

void mutex_init(Mutex *m, uint16_t rank, const char *name) {
    if (!m) return;
    spin_lock_init(&m->waitq_lock, LOCK_RANK_WAITQ, 0u, "mutex_waitq");
    m->owner       = NULL;
    m->wait_head   = NULL;
    m->wait_tail   = NULL;
    m->rank        = rank;
    m->pad         = 0u;
    m->name        = name;
    m->acquires    = 0ULL;
    m->contentions = 0ULL;
}

void mutex_lock(Mutex *m) {
    if (!m) return;
    uint64_t rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    assert_can_sleep("mutex_lock");

    void *cur = sched_current_thread_opaque();
    if (!cur) cur = (void *)(uintptr_t)1;

    if (atomic_load_acquire(&m->owner) == cur) {
#ifdef DIMON_SELFTEST
        if (atomic_load_acquire(&g_lockdep_expect_violation) != 0) {
            atomic_fetch_add_acq_rel(&g_lockdep_violations_caught, 1u);
            return;
        }
        kernel_panic("mutex recursive acquire: %s (rank=%u, thread=%p, rip=0x%llX)",
                     m->name ? m->name : "?", (unsigned)m->rank, cur, (unsigned long long)rip);
#else
        serial_printf("[ERROR] mutex_lock: recursive acquire of %s\n", m->name ? m->name : "?");
        return;
#endif
    }

    if (sched_kernel_should_abort_sleep()) {
        sched_kernel_thread_exit();
    }

#ifdef DIMON_SELFTEST
    sched_thread_mutex_check_rank(cur, m->rank, m->name, rip);
#endif

    uintptr_t fl = spin_lock_irqsave(&m->waitq_lock);
    for (;;) {
        if (m->owner == NULL) {
            atomic_store_release(&m->owner, cur);
            m->acquires++;
            sched_thread_mutex_push(cur, m, m->rank, m->name, rip);
            spin_unlock_irqrestore(&m->waitq_lock, fl);
            break;
        }
        if (m->owner == cur) {
            spin_unlock_irqrestore(&m->waitq_lock, fl);
            break;
        }

        /* Publish wait_mutex (SEQ_CST) before checking kill_pending (SEQ_CST)
         * to close the Dekker race against thread_kill() cancelling a waiter. */
        sched_thread_set_wait_mutex(cur, m);
        if (sched_kernel_should_abort_sleep()) {
            sched_thread_set_wait_mutex(cur, NULL);
            spin_unlock_irqrestore(&m->waitq_lock, fl);
            sched_thread_wait_cancel_barrier(cur);
            sched_kernel_thread_exit();
        }

        m->contentions++;
        sched_thread_set_wait_rip(cur, rip);
        sched_thread_set_wait_next(cur, NULL);
        if (m->wait_tail) {
            sched_thread_set_wait_next(m->wait_tail, cur);
            m->wait_tail = cur;
        } else {
            m->wait_head = cur;
            m->wait_tail = cur;
        }

        /* Atomically transitions current thread to TH_SLEEPING while waitq_lock
         * is still held, releases waitq_lock, schedules another thread, and
         * restores irq flags once woken up. */
        sched_sleep_unlock_waitq(&m->waitq_lock, fl);

        /* Wait until any concurrent thread_kill() waitq removal finishes before
         * returning ownership or exiting. */
        sched_thread_wait_cancel_barrier(cur);

        if (atomic_load_acquire(&m->owner) == cur) {
            /* Ownership and held_mutex_depth were transferred atomically by
             * mutex_unlock() under waitq_lock during direct handoff. */
            break;
        }
        if (sched_kernel_should_abort_sleep()) {
            sched_kernel_thread_exit();
        }
        fl = spin_lock_irqsave(&m->waitq_lock);
    }
}

int mutex_remove_waiter(Mutex *m, void *th) {
    if (!m || !th) return 0;
    uintptr_t fl = spin_lock_irqsave(&m->waitq_lock);
    void *prev = NULL;
    void *cur = m->wait_head;
    int removed = 0;
    while (cur) {
        void *next = sched_thread_get_wait_next(cur);
        if (cur == th) {
            if (prev) {
                sched_thread_set_wait_next(prev, next);
            } else {
                m->wait_head = next;
            }
            if (m->wait_tail == cur) {
                m->wait_tail = prev;
            }
            sched_thread_set_wait_next(cur, NULL);
            sched_thread_set_wait_mutex(cur, NULL);
            removed = 1;
            break;
        }
        prev = cur;
        cur = next;
    }
    spin_unlock_irqrestore(&m->waitq_lock, fl);
    return removed;
}

void mutex_unlock(Mutex *m) {
    if (!m) return;
    void *cur = sched_current_thread_opaque();
    if (!cur) cur = (void *)(uintptr_t)1;

    uintptr_t fl = spin_lock_irqsave(&m->waitq_lock);
    if (m->owner != cur) {
        void *actual = m->owner;
        spin_unlock_irqrestore(&m->waitq_lock, fl);
#ifdef DIMON_SELFTEST
        if (atomic_load_acquire(&g_lockdep_expect_violation) != 0) {
            atomic_fetch_add_acq_rel(&g_lockdep_violations_caught, 1u);
            return;
        }
        kernel_panic("mutex non-owner unlock: %s (owner=%p cur=%p)",
                     m->name ? m->name : "?", actual, cur);
#else
        serial_printf("[ERROR] mutex_unlock: non-owner unlock of %s (owner=%p cur=%p)\n",
                      m->name ? m->name : "?", actual, cur);
        return;
#endif
    }

    sched_thread_mutex_pop(cur, m);
    void *next = m->wait_head;
    if (next) {
        m->wait_head = sched_thread_get_wait_next(next);
        if (!m->wait_head) m->wait_tail = NULL;
        sched_thread_set_wait_next(next, NULL);
        sched_thread_set_wait_mutex(next, NULL);
        atomic_store_release(&m->owner, next);
        m->acquires++;
        sched_thread_mutex_push(next, m, m->rank, m->name, sched_thread_get_wait_rip(next));
    } else {
        atomic_store_release(&m->owner, NULL);
    }
    spin_unlock_irqrestore(&m->waitq_lock, fl);

    if (next) {
        sched_wakeup_thread(next);
    }
}

void lock_dump_held_for_panic(void) {
    CpuLocal *cpu = lock_safe_this_cpu();
    if (!cpu) return;
    serial_printf("Locks  : cpu=%u preempt_count=%d irq_depth=%d",
                  (unsigned)cpu->cpu_index, (int)cpu->preempt_count, (int)cpu->irq_depth);
#ifdef DIMON_SELFTEST
    uint32_t d = cpu->held_lock_depth;
    if (d > LOCKDEP_MAX_DEPTH) d = LOCKDEP_MAX_DEPTH;
    serial_printf(" held_spinlocks=%u\n", (unsigned)d);
    for (uint32_t i = 0; i < d; i++) {
        serial_printf("  spin[%u]: %s (rank=%u sub=%u rip=0x%llX)\n",
                      (unsigned)i,
                      cpu->held_locks[i].name ? cpu->held_locks[i].name : "?",
                      (unsigned)cpu->held_locks[i].rank,
                      (unsigned)cpu->held_locks[i].sub_rank,
                      (unsigned long long)cpu->held_locks[i].acquire_rip);
    }
    void *cur = sched_current_thread_opaque();
    if (cur) {
        sched_thread_mutex_dump_for_panic(cur);
    }
#else
    serial_printf("\n");
#endif
}
