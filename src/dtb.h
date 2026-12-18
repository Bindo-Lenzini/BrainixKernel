// BrainixKernel — dtb.h
#ifndef BRAINIX_DTB_H
#define BRAINIX_DTB_H

#include <stdint.h>

#define DTB_MAX_RAM_BANKS 4
#define DTB_MAX_CPUS 8

typedef struct {
    uint64_t base;
    uint64_t size;
} ram_bank_t;

typedef struct {
    uint64_t base;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    char     format[16];
    int      valid;
} fb_info_t;

typedef struct {
    uint64_t ecam_base;
    uint64_t ecam_size;
} pci_ecam_t;

typedef struct {
    uint64_t base;
    uint64_t size;
    uint32_t irq[4];
    int      irq_count;
} smmu_info_t;

typedef enum {
    DTB_PSCI_NONE = 0,
    DTB_PSCI_HVC,
    DTB_PSCI_SMC,
} dtb_psci_method_t;

void dtb_set(void *ptr);
const void *dtb_get_ptr(void);
int dtb_get_ram_banks(ram_bank_t *out, int max);
int dtb_get_framebuffer(fb_info_t *out);
int dtb_get_pci_ecam(pci_ecam_t *out);
int dtb_get_smmu(smmu_info_t *out);
int dtb_get_model(char *out, uint32_t cap);
int dtb_get_compatible(char *out, uint32_t cap);
int dtb_get_psci_method(dtb_psci_method_t *out);
int dtb_get_cpu_ids(uint64_t *out, int max);

#endif