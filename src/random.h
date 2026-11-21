// BrainixKernel — boot entropy / KASLR seed.
#ifndef BRAINIX_RANDOM_H
#define BRAINIX_RANDOM_H

#include <stdint.h>

void     random_init(void);
uint64_t random_u64(void);
uint64_t kaslr_seed(void);

#endif
