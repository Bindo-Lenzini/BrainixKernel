#ifndef BRAINIX_SPINLOCK_H
#define BRAINIX_SPINLOCK_H

#include <stdint.h>

typedef struct {
    volatile uint32_t locked;
} spinlock_t;

typedef uint64_t spinlock_irq_state_t;

#define SPINLOCK_INIT { 0 }

static inline void spinlock_init(spinlock_t *lock) {
    lock->locked = 0;
}

// These leave local interrupts enabled; do not use if an interrupt handler
// on this CPU can acquire the same lock.
static inline void spinlock_lock(spinlock_t *lock) {
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) != 0) {
#if defined(__aarch64__)
        __asm__ volatile("wfe" ::: "memory");
#endif
    }
}

static inline void spinlock_unlock(spinlock_t *lock) {
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
#if defined(__aarch64__)
    __asm__ volatile("sev" ::: "memory");
#endif
}

static inline spinlock_irq_state_t spinlock_lock_irqsave(spinlock_t *lock) {
    spinlock_irq_state_t irq_state = 0;
#if defined(__aarch64__) && defined(__STDC_HOSTED__) && !__STDC_HOSTED__
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2\n\tisb"
                     : "=r"(irq_state)
                     :
                     : "memory");
#endif
    spinlock_lock(lock);
    return irq_state;
}

static inline void spinlock_unlock_irqrestore(
    spinlock_t *lock, spinlock_irq_state_t irq_state) {
    spinlock_unlock(lock);
#if defined(__aarch64__) && defined(__STDC_HOSTED__) && !__STDC_HOSTED__
    __asm__ volatile("msr daif, %0\n\tisb"
                     :
                     : "r"(irq_state)
                     : "memory");
#else
    (void)irq_state;
#endif
}

#endif // BRAINIX_SPINLOCK_H
