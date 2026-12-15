#ifndef DIMON_ARCH_X86_SPINLOCK_H
#define DIMON_ARCH_X86_SPINLOCK_H

#include <stdint.h>
#include "io.h"

/* Minimal SMP-safe IRQ-saving spinlock using atomic cmpxchg + pause.
 * Protects shared resources that must remain safe across multiple CPUs
 * (such as the MMIO virtual window allocator and the SMP serial port). */
typedef struct {
    volatile uint32_t locked;
} SpinLock;

#define SPINLOCK_INIT { 0u }

static inline uintptr_t spin_lock_irqsave(SpinLock *lk) {
    uintptr_t flags = irq_save();
    for (;;) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&lk->locked, &expected, 1u, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return flags;
        }
        while (__atomic_load_n(&lk->locked, __ATOMIC_RELAXED) != 0u) {
            __asm__ volatile("pause" : : : "memory");
        }
    }
}

static inline void spin_unlock_irqrestore(SpinLock *lk, uintptr_t flags) {
    __atomic_store_n(&lk->locked, 0u, __ATOMIC_RELEASE);
    irq_restore(flags);
}

#endif /* DIMON_ARCH_X86_SPINLOCK_H */
