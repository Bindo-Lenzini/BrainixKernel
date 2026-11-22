#ifndef BRAINIX_CAP_H
#define BRAINIX_CAP_H

#include <stdint.h>
#include "spinlock.h"

// Базовые права (битовая маска)
#define CAP_RIGHT_READ    (1 << 0)
#define CAP_RIGHT_WRITE   (1 << 1)
#define CAP_RIGHT_EXEC    (1 << 2)
#define CAP_RIGHT_DERIVE  (1 << 3)
#define CAP_RIGHT_REVOKE  (1 << 4)

typedef enum {
    CAP_TYPE_NONE = 0,
    CAP_TYPE_VMEM,
    CAP_TYPE_PMEM,
    CAP_TYPE_IRQ,
    CAP_TYPE_IPC_END,
    CAP_TYPE_VFS_NODE
} cap_type_t;

typedef struct {
    uint32_t rights;
    uint32_t type;
    uint64_t object_ptr;
    uint32_t generation;
    uint32_t _pad;
} cap_t;

#define CSPACE_SIZE 64
typedef struct {
    spinlock_t lock;
    cap_t caps[CSPACE_SIZE];
    uint32_t used;
} cspace_t;

void cspace_init(cspace_t *cs);
int cspace_alloc(cspace_t *cs, cap_type_t type, uint64_t obj, uint32_t rights, uint32_t *out_cindex);

#endif
