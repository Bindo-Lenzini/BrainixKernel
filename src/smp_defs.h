#ifndef BRAINIX_SMP_DEFS_H
#define BRAINIX_SMP_DEFS_H

// Single source of truth for the CPU limit. Kept free of C declarations so
// _start.S can include it directly.
#define SMP_MAX_CPUS 4

#endif
