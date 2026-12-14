#ifndef BRAINIX_SMP_H
#define BRAINIX_SMP_H

#include "smp_defs.h"

#define SMP_SGI_RESCHEDULE 0u
// TLB invalidation is synchronous across PEs via the inner-shareable `is`
// variants of the maintenance operations (mmu_flush_asid uses `tlbi aside1is`;
// the global asid==0 paths use `tlbi vmalle1is`), so no separate TLB-shootdown
// SGI is needed.

int smp_start_secondary_cpus(void);
void smp_release_secondaries(void);
void smp_send_sgi(uint32_t logical_id, uint32_t sgi);
void smp_reschedule_others(void);

#endif
