#include "cap.h"

void cspace_init(cspace_t *cs) {
    if (!cs) return;
    spinlock_init(&cs->lock);
    for (int i = 0; i < CSPACE_SIZE; i++) {
        cs->caps[i].rights = 0;
        cs->caps[i].type = CAP_TYPE_NONE;
        cs->caps[i].object_ptr = 0;
        cs->caps[i].generation = 0;
    }
    cs->used = 0;
}

int cspace_alloc(cspace_t *cs, cap_type_t type, uint64_t obj, uint32_t rights, uint32_t *out_cindex) {
    if (!cs || !out_cindex) return -1;
    spinlock_lock(&cs->lock);
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (cs->caps[i].type == CAP_TYPE_NONE) {
            cs->caps[i].type = type;
            cs->caps[i].object_ptr = obj;
            cs->caps[i].rights = rights;
            cs->caps[i].generation++;
            cs->used++;
            *out_cindex = i;
            spinlock_unlock(&cs->lock);
            return 0;
        }
    }
    spinlock_unlock(&cs->lock);
    return -1;
}
