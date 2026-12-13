#ifndef BRAINIX_SMP_H
#define BRAINIX_SMP_H

#include "smp_defs.h"

#define SMP_SGI_RESCHEDULE 0u
#define SMP_SGI_TLB        1u

int smp_start_secondary_cpus(void);
void smp_release_secondaries(void);
void smp_send_sgi(uint32_t logical_id, uint32_t sgi);
void smp_reschedule_others(void);

#endif
