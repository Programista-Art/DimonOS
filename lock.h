#ifndef DIMON_LOCK_H
#define DIMON_LOCK_H

#include <stdint.h>
#include <stddef.h>

/* Architecture-independent locking, lock-rank checking, preemption/IRQ context
 * tracking, sleeping mutexes, and atomic helpers (built strictly on __atomic
 * builtins — zero volatile flags used as locks anywhere in the kernel). */

/* --- Atomic helpers (strictly GCC __atomic builtins with explicit memory order) --- */
#define atomic_load_relaxed(ptr)            __atomic_load_n((ptr), __ATOMIC_RELAXED)
#define atomic_load_acquire(ptr)            __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#define atomic_store_relaxed(ptr, val)      __atomic_store_n((ptr), (val), __ATOMIC_RELAXED)
#define atomic_store_release(ptr, val)      __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#define atomic_fetch_add_relaxed(ptr, val)  __atomic_fetch_add((ptr), (val), __ATOMIC_RELAXED)
#define atomic_fetch_add_acq_rel(ptr, val)  __atomic_fetch_add((ptr), (val), __ATOMIC_ACQ_REL)
#define atomic_fetch_sub_acq_rel(ptr, val)  __atomic_fetch_sub((ptr), (val), __ATOMIC_ACQ_REL)
#define atomic_add_fetch_acq_rel(ptr, val)  __atomic_add_fetch((ptr), (val), __ATOMIC_ACQ_REL)
#define atomic_exchange_acq_rel(ptr, val)   __atomic_exchange_n((ptr), (val), __ATOMIC_ACQ_REL)
#define atomic_cmpxchg_acq_rel(ptr, exp, des) \
    __atomic_compare_exchange_n((ptr), (exp), (des), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
#define atomic_or_acq_rel(ptr, mask)        __atomic_fetch_or((ptr), (mask), __ATOMIC_ACQ_REL)
#define atomic_and_acq_rel(ptr, mask)       __atomic_fetch_and((ptr), (mask), __ATOMIC_ACQ_REL)

static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" : : : "memory");
#else
    __asm__ volatile("" : : : "memory");
#endif
}

/* --- Static Lock Ranks (strictly increasing acquisition order per CPU/thread) --- */
typedef enum {
    LOCK_RANK_NONE       = 0,

    /* Sleeping Mutexes (10..19): must never be acquired with spinlock/preempt/IRQ off */
    LOCK_RANK_LEGACY     = 10, /* g_legacy_mutex (dimonfs / ATA / desktop FS) */
    LOCK_RANK_TEST_MUTEX = 15, /* Selftest mutexes */

    /* Spinlocks (20..90): strictly increasing per CPU */
    LOCK_RANK_PROC       = 20, /* g_proc_lock (process & thread table) */
    LOCK_RANK_WAITQ      = 25, /* Mutex internal wait-queue spinlock */
    LOCK_RANK_RUNQ       = 30, /* Per-CPU runqueue (sub_rank = cpu_index, a < b) */
    LOCK_RANK_TEST_SPIN1 = 32, /* Selftest spinlock A */
    LOCK_RANK_TEST_SPIN2 = 34, /* Selftest spinlock B */
    LOCK_RANK_HEAP       = 40, /* g_heap_lock (kmalloc / kfree) */
    LOCK_RANK_MMIO       = 45, /* g_mmio_lock (MMIO virtual window & alloc table) */
    LOCK_RANK_VMM_AS     = 50, /* Per-address-space page table lock */
    LOCK_RANK_VMM_KERNEL = 55, /* Kernel-half page tables / stack / heap mapping */
    LOCK_RANK_PMM        = 60, /* g_pmm_lock (PMM frame bitmap) */
    LOCK_RANK_BUDGET     = 65, /* g_budget_lock (global user memory budget) */
    LOCK_RANK_TLB        = 70, /* g_tlb_lock (TLB shootdown coordinator) */
    LOCK_RANK_RNG        = 75, /* g_rng_lock (PRNG & HW RNG fallback state) */
    LOCK_RANK_INPUT      = 80, /* g_input_lock (PS/2 keyboard & mouse ring buffers) */
    LOCK_RANK_SPEAKER    = 85, /* g_speaker_lock (PC speaker timer & gate) */
    LOCK_RANK_SERIAL     = 90  /* g_serial_lock (COM1 UART — strict leaf lock) */
} LockRank;

#define LOCK_NO_OWNER 0xFFFFFFFFu

/* --- Fair Ticket SpinLock --- */
typedef struct SpinLock {
    uint32_t    next_ticket;
    uint32_t    now_serving;
    uint16_t    rank;
    uint16_t    sub_rank;
    const char *name;
#ifdef DIMON_SELFTEST
    uint32_t    owner_cpu;
    uint64_t    acquire_rip;
    uint64_t    acquires;
    uint64_t    contentions;
#endif
} SpinLock;

#ifdef DIMON_SELFTEST
#define SPINLOCK_INIT_SUBRANK(rk, sub, nm) \
    { 0u, 0u, (uint16_t)(rk), (uint16_t)(sub), (nm), LOCK_NO_OWNER, 0ULL, 0ULL, 0ULL }
#else
#define SPINLOCK_INIT_SUBRANK(rk, sub, nm) \
    { 0u, 0u, (uint16_t)(rk), (uint16_t)(sub), (nm) }
#endif

#define SPINLOCK_INIT_RANK(rk, nm) SPINLOCK_INIT_SUBRANK(rk, 0u, nm)

/* --- Sleeping Mutex (FIFO wait queue backed by a SpinLock) --- */
typedef struct Mutex {
    SpinLock    waitq_lock;
    void       *owner;
    void       *wait_head;
    void       *wait_tail;
    uint16_t    rank;
    uint16_t    pad;
    const char *name;
    uint64_t    acquires;
    uint64_t    contentions;
} Mutex;

#define MUTEX_INIT_RANK(rk, nm) \
    { SPINLOCK_INIT_RANK(LOCK_RANK_WAITQ, "mutex_waitq"), NULL, NULL, NULL, (uint16_t)(rk), 0u, (nm), 0ULL, 0ULL }

#ifdef BAREMETAL

void      spin_lock_init(SpinLock *lk, uint16_t rank, uint16_t sub_rank, const char *name);
void      spin_lock(SpinLock *lk);
void      spin_unlock(SpinLock *lk);
uintptr_t spin_lock_irqsave(SpinLock *lk);
void      spin_unlock_irqrestore(SpinLock *lk, uintptr_t flags);
int       spin_trylock(SpinLock *lk);
int       spin_trylock_irqsave(SpinLock *lk, uintptr_t *out_flags);
void      spin_force_unlock_for_panic(SpinLock *lk);

void      mutex_init(Mutex *m, uint16_t rank, const char *name);
void      mutex_lock(Mutex *m);
void      mutex_unlock(Mutex *m);
int       mutex_remove_waiter(Mutex *m, void *th);

/* Per-CPU preemption and interrupt context tracking. */
void      preempt_disable(void);
void      preempt_enable(void);
void      irq_enter(void);
void      irq_exit(void);
int       preempt_count_get(void);
int       irq_depth_get(void);
void      assert_can_sleep(const char *where);

/* Diagnostic helper called from kernel_panic() / exception panic dump. */
void      lock_dump_held_for_panic(void);

/* Scheduler and subsystem callbacks implemented in arch/x86/kernel.c & mm.c. */
void     *sched_current_thread_opaque(void);
void      sched_thread_set_wait_next(void *th, void *next);
void     *sched_thread_get_wait_next(void *th);
void      sched_thread_set_wait_mutex(void *th, Mutex *m);
Mutex    *sched_thread_get_wait_mutex(void *th);
void      sched_thread_set_wait_rip(void *th, uint64_t rip);
uint64_t  sched_thread_get_wait_rip(void *th);
void      sched_thread_wait_cancel_barrier(void *th);
int       sched_kernel_should_abort_sleep(void);
void      sched_kernel_thread_exit(void) __attribute__((noreturn));
void      sched_sleep_unlock_waitq(SpinLock *waitq_lock, uintptr_t irq_flags);
void      sched_wakeup_thread(void *th);
void      sched_preempt_schedule(void);
void      sched_thread_mutex_push(void *th, const void *m, uint16_t rank,
                                  const char *name, uint64_t rip);
void      sched_thread_mutex_pop(void *th, const void *m);
int       kernel_panic_is_active(void);
void      vmm_tlb_poll_local(void);

#ifdef DIMON_SELFTEST
void      lockdep_expect_violation(int enable);
uint32_t  lockdep_violations_caught(void);
void      lockdep_reset_violations(void);
void      lock_mark_percpu_ready(void);
void      sched_thread_mutex_check_rank(void *th, uint16_t rank, const char *name, uint64_t rip);
void      sched_thread_mutex_dump_for_panic(void *th);
#else
void      lock_mark_percpu_ready(void);
#endif

#else /* Host builds (dimon-mkiso, unit tests): single-threaded no-ops */

static inline void spin_lock_init(SpinLock *lk, uint16_t rank, uint16_t sub_rank, const char *name) {
    lk->next_ticket = 0u; lk->now_serving = 0u; lk->rank = rank; lk->sub_rank = sub_rank; lk->name = name;
}
static inline void      spin_lock(SpinLock *lk) { (void)lk; }
static inline void      spin_unlock(SpinLock *lk) { (void)lk; }
static inline uintptr_t spin_lock_irqsave(SpinLock *lk) { (void)lk; return 0; }
static inline void      spin_unlock_irqrestore(SpinLock *lk, uintptr_t flags) { (void)lk; (void)flags; }
static inline int       spin_trylock(SpinLock *lk) { (void)lk; return 1; }
static inline int       spin_trylock_irqsave(SpinLock *lk, uintptr_t *f) { (void)lk; if (f) *f = 0; return 1; }
static inline void      mutex_init(Mutex *m, uint16_t rank, const char *name) {
    spin_lock_init(&m->waitq_lock, LOCK_RANK_WAITQ, 0u, "mutex_waitq");
    m->owner = NULL; m->wait_head = NULL; m->wait_tail = NULL;
    m->rank = rank; m->pad = 0u; m->name = name; m->acquires = 0ULL; m->contentions = 0ULL;
}
static inline void      mutex_lock(Mutex *m) { (void)m; }
static inline void      mutex_unlock(Mutex *m) { (void)m; }
static inline void      preempt_disable(void) {}
static inline void      preempt_enable(void) {}
static inline void      assert_can_sleep(const char *where) { (void)where; }

#endif /* BAREMETAL */

#endif /* DIMON_LOCK_H */
