// BrainixKernel — uaccess.h
// Безопасные копирования между kernel и user-памятью.

#ifndef BRAINIX_UACCESS_H
#define BRAINIX_UACCESS_H

#include <stdint.h>

// Per-CPU recovery window for copy_from_user/copy_to_user. Kept in
// cpu_local_t so concurrent faults on different CPUs cannot overwrite each
// other's recovery address.
typedef struct {
    uint64_t recovery_elr;
    uint64_t start;
    uint64_t end;
    volatile uint64_t active;
} uaccess_state_t;

uaccess_state_t *uaccess_state(void);
void uaccess_begin(uint64_t start, uint64_t end, uint64_t recovery_elr);
void uaccess_end(void);

// Возврат: 0 = успех, -1 = fault при доступе к user-памяти.
int copy_from_user(void *dst, const void *user_src, uint64_t len);
int copy_to_user  (void *user_dst, const void *src, uint64_t len);

#endif
