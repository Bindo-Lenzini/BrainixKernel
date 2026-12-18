// BrainixKernel — dtb.c
// FDT-парсер. g_dtb — KVA. Все reads через KVA.
// RAM banks отдаются как PA (используются physmem как PA).
// PCIe ECAM отдаётся как KVA (callers используют как memory).

#include <stdint.h>
#include <stddef.h>
#include "dtb.h"
#include "mmu.h"

#define FDT_MAGIC      0xD00DFEEDu
#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_NOP        4u
#define FDT_END        9u
#define FDT_HEADER_SIZE 40u

typedef struct {
    const uint8_t *structure;
    const uint8_t *strings;
    uint32_t structure_size;
    uint32_t strings_size;
} fdt_view_t;

static const void *g_dtb = 0;

void dtb_set(void *ptr) { g_dtb = ptr; }
const void *dtb_get_ptr(void) { return g_dtb; }

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static inline uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
static int name_is(const char *s, const char *prefix) {
    while (*prefix) { if (*s++ != *prefix++) return 0; }
    return (*s == '\0' || *s == '@');
}
static int str_eq(const char *a, const char *b) {
    while (*a && *b) { if (*a++ != *b++) return 0; }
    return *a == '\0' && *b == '\0';
}
static int compat_contains(const uint8_t *val, uint32_t len, const char *s) {
    uint32_t off = 0;
    while (off < len) {
        const char *cur = (const char *)(val + off);
        uint32_t l = 0;
        while (off + l < len && cur[l]) l++;
        if (str_eq(cur, s)) return 1;
        off += l + 1;
    }
    return 0;
}

static int fdt_view_init(fdt_view_t *view) {
    if (!g_dtb || !view) return 0;
    const uint8_t *base = (const uint8_t *)g_dtb;
    if (be32(base) != FDT_MAGIC) return 0;

    uint32_t total = be32(base + 4);
    uint32_t structure_offset = be32(base + 8);
    uint32_t strings_offset = be32(base + 12);
    uint32_t strings_size = be32(base + 32);
    uint32_t structure_size = be32(base + 36);
    if (total < FDT_HEADER_SIZE ||
        structure_offset > total || structure_size > total - structure_offset ||
        strings_offset > total || strings_size > total - strings_offset) {
        return 0;
    }

    view->structure = base + structure_offset;
    view->strings = base + strings_offset;
    view->structure_size = structure_size;
    view->strings_size = strings_size;
    return 1;
}

static const char *fdt_property_name(const fdt_view_t *view, uint32_t offset) {
    if (offset >= view->strings_size) return 0;
    const char *name = (const char *)(view->strings + offset);
    uint32_t i = offset;
    while (i < view->strings_size && view->strings[i] != 0) i++;
    return i < view->strings_size ? name : 0;
}

static int fdt_advance_value(const fdt_view_t *view, uint32_t *offset,
                             uint32_t length) {
    if (*offset > view->structure_size ||
        length > view->structure_size - *offset) {
        return 0;
    }

    uint32_t end = *offset + length;
    if (end > UINT32_MAX - 3u) return 0;
    uint32_t aligned_end = (end + 3u) & ~3u;
    if (aligned_end > view->structure_size) return 0;
    *offset = aligned_end;
    return 1;
}

static int fdt_node_name(const fdt_view_t *view, uint32_t *offset,
                         const char **name) {
    uint32_t start = *offset;
    uint32_t end = start;
    while (end < view->structure_size && view->structure[end] != 0) end++;
    if (end == view->structure_size) return 0;

    uint32_t next = (end + 4u) & ~3u;
    if (next < end || next > view->structure_size) return 0;
    *name = (const char *)(view->structure + start);
    *offset = next;
    return 1;
}

static int fdt_string_is(const uint8_t *value, uint32_t length,
                         const char *expected) {
    uint32_t i = 0;
    while (expected[i] != '\0') {
        if (i >= length || value[i] != (uint8_t)expected[i]) return 0;
        i++;
    }
    return i + 1 == length && value[i] == 0;
}

int dtb_get_smmu(smmu_info_t *out) {
    if (!out) return 0;
    out->base = 0;
    out->size = 0;
    out->irq_count = 0;

    fdt_view_t view;
    if (!fdt_view_init(&view)) return 0;

    uint32_t offset = 0;
    int depth = -1;
    int smmu_depth = -1;
    int is_smmu = 0;
    uint64_t reg_base = 0, reg_size = 0;

    while (offset <= view.structure_size &&
           view.structure_size - offset >= 4) {
        uint32_t token = be32(view.structure + offset);
        offset += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name;
            if (!fdt_node_name(&view, &offset, &name)) return 0;
            depth++;
            if (depth == 1 && name_is(name, "smmuv3")) smmu_depth = depth;
            is_smmu = 0;
            reg_base = 0;
            reg_size = 0;
        } else if (token == FDT_END_NODE) {
            if (depth == smmu_depth) {
                if (is_smmu && reg_base && reg_size) {
                    out->base = reg_base;
                    out->size = reg_size;
                    return 1;
                }
                smmu_depth = -1;
            }
            if (depth < 0) return 0;
            depth--;
        } else if (token == FDT_PROP) {
            if (view.structure_size - offset < 8) return 0;
            uint32_t length = be32(view.structure + offset);
            uint32_t name_offset = be32(view.structure + offset + 4);
            offset += 8;
            uint32_t value_offset = offset;
            if (!fdt_advance_value(&view, &offset, length)) return 0;

            const char *name = fdt_property_name(&view, name_offset);
            if (!name) return 0;
            const uint8_t *value = view.structure + value_offset;

            if (depth == smmu_depth && str_eq(name, "compatible")) {
                if (compat_contains(value, length, "arm,smmu-v3"))
                    is_smmu = 1;
            } else if (depth == smmu_depth && str_eq(name, "reg") &&
                       length >= 16) {
                reg_base = be64(value);
                reg_size = be64(value + 8);
            } else if (depth == smmu_depth && str_eq(name, "interrupts")) {
                uint32_t n = length / 12;
                for (uint32_t i = 0; i < n && i < 4; i++) {
                    out->irq[out->irq_count++] = be32(value + i * 12 + 4);
                }
            }
        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            break;
        } else {
            return 0;
        }
    }
    return 0;
}

// Copy a root-node string property (`model`, `compatible`) into `out`.
// Only the first NUL-terminated string of a `compatible` list is returned.
// Returns 1 when the property exists and fits, 0 otherwise.
static int dtb_copy_root_string(const char *prop, char *out, uint32_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';

    fdt_view_t view;
    if (!fdt_view_init(&view)) return 0;

    uint32_t offset = 0;
    int depth = -1;
    while (offset <= view.structure_size &&
           view.structure_size - offset >= 4) {
        uint32_t token = be32(view.structure + offset);
        offset += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name;
            if (!fdt_node_name(&view, &offset, &name)) return 0;
            depth++;
        } else if (token == FDT_END_NODE) {
            if (depth < 0) return 0;
            depth--;
        } else if (token == FDT_PROP) {
            if (view.structure_size - offset < 8) return 0;
            uint32_t length = be32(view.structure + offset);
            uint32_t name_offset = be32(view.structure + offset + 4);
            offset += 8;
            uint32_t value_offset = offset;
            if (!fdt_advance_value(&view, &offset, length)) return 0;
            if (depth != 0) continue;

            const char *name = fdt_property_name(&view, name_offset);
            if (!name) return 0;
            if (!str_eq(name, prop)) continue;

            const char *value = (const char *)(view.structure + value_offset);
            uint32_t n = 0;
            while (n < length && value[n]) n++;
            if (n >= cap) return 0;
            for (uint32_t i = 0; i < n; i++) out[i] = value[i];
            out[n] = '\0';
            return 1;
        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            break;
        } else {
            return 0;
        }
    }
    return 0;
}

int dtb_get_model(char *out, uint32_t cap) {
    return dtb_copy_root_string("model", out, cap);
}

int dtb_get_compatible(char *out, uint32_t cap) {
    return dtb_copy_root_string("compatible", out, cap);
}

int dtb_get_psci_method(dtb_psci_method_t *out) {
    if (!out) return 0;
    *out = DTB_PSCI_NONE;

    fdt_view_t view;
    if (!fdt_view_init(&view)) return 0;

    uint32_t offset = 0;
    int depth = -1;
    int psci_depth = -1;
    while (offset <= view.structure_size &&
           view.structure_size - offset >= 4) {
        uint32_t token = be32(view.structure + offset);
        offset += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name;
            if (!fdt_node_name(&view, &offset, &name)) return 0;
            depth++;
            if (depth == 1 && str_eq(name, "psci")) psci_depth = depth;
        } else if (token == FDT_END_NODE) {
            if (depth == psci_depth) psci_depth = -1;
            if (depth < 0) return 0;
            depth--;
        } else if (token == FDT_PROP) {
            if (view.structure_size - offset < 8) return 0;
            uint32_t length = be32(view.structure + offset);
            uint32_t name_offset = be32(view.structure + offset + 4);
            offset += 8;
            uint32_t value_offset = offset;
            if (!fdt_advance_value(&view, &offset, length)) return 0;

            const char *name = fdt_property_name(&view, name_offset);
            if (!name) return 0;
            const uint8_t *value = view.structure + value_offset;
            if (depth == psci_depth && str_eq(name, "method")) {
                if (fdt_string_is(value, length, "hvc"))
                    *out = DTB_PSCI_HVC;
                else if (fdt_string_is(value, length, "smc"))
                    *out = DTB_PSCI_SMC;
                return *out != DTB_PSCI_NONE;
            }
        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            return 0;
        } else {
            return 0;
        }
    }
    return 0;
}

int dtb_get_cpu_ids(uint64_t *out, int max) {
    if (!out || max <= 0) return 0;

    fdt_view_t view;
    if (!fdt_view_init(&view)) return 0;

    uint32_t offset = 0;
    int depth = -1;
    int cpus_depth = -1;
    int cpu_depth = -1;
    uint32_t address_cells = 1;
    uint64_t cpu_id = 0;
    int cpu_has_reg = 0;
    int cpu_enabled = 1;
    int count = 0;
    int saw_root = 0;
    int ended = 0;

    while (offset <= view.structure_size &&
           view.structure_size - offset >= 4) {
        uint32_t token = be32(view.structure + offset);
        offset += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name;
            if (!fdt_node_name(&view, &offset, &name)) return 0;
            depth++;
            if (depth == 0) saw_root = 1;
            if (depth == 1 && str_eq(name, "cpus")) {
                cpus_depth = depth;
            } else if (cpus_depth >= 0 && depth == cpus_depth + 1 &&
                       name_is(name, "cpu")) {
                cpu_depth = depth;
                cpu_id = 0;
                cpu_has_reg = 0;
                cpu_enabled = 1;
            }
        } else if (token == FDT_END_NODE) {
            if (depth == cpu_depth) {
                if (cpu_enabled && cpu_has_reg) {
                    for (int i = 0; i < count; i++) {
                        if (out[i] == cpu_id) return 0;
                    }
                    if (count >= max) return 0;
                    out[count++] = cpu_id;
                }
                cpu_depth = -1;
            }
            if (depth == cpus_depth) cpus_depth = -1;
            if (depth < 0) return 0;
            depth--;
        } else if (token == FDT_PROP) {
            if (view.structure_size - offset < 8) return 0;
            uint32_t length = be32(view.structure + offset);
            uint32_t name_offset = be32(view.structure + offset + 4);
            offset += 8;
            uint32_t value_offset = offset;
            if (!fdt_advance_value(&view, &offset, length)) return 0;

            const char *name = fdt_property_name(&view, name_offset);
            if (!name) return 0;
            const uint8_t *value = view.structure + value_offset;

            if (depth == cpus_depth && str_eq(name, "#address-cells")) {
                if (length != 4) return 0;
                address_cells = be32(value);
                if (address_cells == 0 || address_cells > 2) return 0;
            } else if (depth == cpu_depth && str_eq(name, "reg")) {
                if (address_cells == 1 && length >= 4) {
                    cpu_id = be32(value);
                } else if (address_cells == 2 && length >= 8) {
                    cpu_id = be64(value);
                } else {
                    return 0;
                }
                cpu_has_reg = 1;
            } else if (depth == cpu_depth && str_eq(name, "status") &&
                       fdt_string_is(value, length, "disabled")) {
                cpu_enabled = 0;
            }

        } else if (token == FDT_NOP) {
        } else if (token == FDT_END) {
            ended = 1;
            break;
        } else {
            return 0;
        }
    }

    return ended && saw_root && depth == -1 ? count : 0;
}

int dtb_get_ram_banks(ram_bank_t *out, int max) {
    if (!g_dtb || max <= 0) return 0;

    const uint8_t *base = (const uint8_t *)g_dtb;
    if (be32(base) != FDT_MAGIC) return 0;

    uint32_t off_struct  = be32(base + 8);
    uint32_t off_strings = be32(base + 12);

    const uint8_t *p    = base + off_struct;
    const char    *strs = (const char *)(base + off_strings);

    int depth = 0;
    int in_memory = 0;
    int count = 0;

    for (;;) {
        uint32_t tok = be32(p);
        p += 4;

        if (tok == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t len = 0;
            while (name[len]) len++;
            p += (len + 4) & ~(size_t)3;
            depth++;
            if (depth == 2 && name_is(name, "memory")) in_memory = 1;
        } else if (tok == FDT_END_NODE) {
            if (depth == 2 && in_memory) in_memory = 0;
            depth--;
        } else if (tok == FDT_PROP) {
            uint32_t len     = be32(p);
            uint32_t nameoff = be32(p + 4);
            p += 8;
            const uint8_t *val = p;
            p += (len + 3) & ~3u;
            if (in_memory) {
                const char *pname = strs + nameoff;
                if (str_eq(pname, "reg")) {
                    uint32_t n = len / 16;
                    for (uint32_t i = 0; i < n && count < max; i++) {
                        out[count].base = be64(val + i * 16);
                        out[count].size = be64(val + i * 16 + 8);
                        count++;
                    }
                }
            }
        } else if (tok == FDT_NOP) {
        } else if (tok == FDT_END) {
            break;
        } else break;
    }
    return count;
}

int dtb_get_framebuffer(fb_info_t *out) {
    (void)out;
    return 0;   // не используется
}

int dtb_get_pci_ecam(pci_ecam_t *out) {
    if (!g_dtb || !out) return 0;

    const uint8_t *base = (const uint8_t *)g_dtb;
    if (be32(base) != FDT_MAGIC) return 0;

    uint32_t off_struct  = be32(base + 8);
    uint32_t off_strings = be32(base + 12);

    const uint8_t *p    = base + off_struct;
    const char    *strs = (const char *)(base + off_strings);

    out->ecam_base = 0;
    out->ecam_size = 0;

    int      in_pci = 0;
    int      has_ecam = 0;
    uint64_t reg_base = 0, reg_size = 0;

    for (;;) {
        uint32_t tok = be32(p);
        p += 4;

        if (tok == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t len = 0;
            while (name[len]) len++;
            p += (len + 4) & ~(size_t)3;
            (void)name;
            in_pci = 0;
            has_ecam = 0;
            reg_base = 0;
            reg_size = 0;
        } else if (tok == FDT_END_NODE) {
            if (in_pci && has_ecam && reg_base && reg_size) {
                // Отдаём KVA. Физический = reg_base; VA = PA + offset.
                out->ecam_base = reg_base + KERNEL_VA_OFFSET;
                out->ecam_size = reg_size;
                return 1;
            }
            in_pci = 0;
        } else if (tok == FDT_PROP) {
            uint32_t len     = be32(p);
            uint32_t nameoff = be32(p + 4);
            p += 8;
            const uint8_t *val = p;
            p += (len + 3) & ~3u;

            const char *pname = strs + nameoff;
            if (str_eq(pname, "compatible")) {
                if (compat_contains(val, len, "pci-host-ecam-generic")) {
                    in_pci = 1;
                    has_ecam = 1;
                }
            } else if (str_eq(pname, "reg") && len >= 16) {
                reg_base = be64(val);
                reg_size = be64(val + 8);
            }
        } else if (tok == FDT_NOP) {
        } else if (tok == FDT_END) {
            break;
        } else break;
    }

    return 0;
}