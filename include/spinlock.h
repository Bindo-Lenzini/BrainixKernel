#ifndef BRAINIX_SPINLOCK_H
#define BRAINIX_SPINLOCK_H

#include <stdint.h>

typedef struct {
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void spinlock_init(spinlock_t *lock) {
    lock->locked = 0;
}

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

#endif // BRAINIX_SPINLOCK_H
