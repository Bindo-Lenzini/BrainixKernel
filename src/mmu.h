// BrainixKernel — mmu.h
#ifndef BRAINIX_MMU_H
#define BRAINIX_MMU_H

#include <stdint.h>

// Смещение ядра: KVA = PA + KERNEL_VA_OFFSET (верхняя половина VA).
#define KERNEL_VA_OFFSET  0xFFFF000000000000ULL

// ---------- MAIR_EL1 (memory attributes) ----------
// Stage-1 MAIR_EL1 encodes an 8-bit attribute per AttrIndx. The kernel uses
// three indices: index 0 for Normal Write-Back cacheable RAM (the linear map
// and the framebuffer — the device DMA-reads the fb after a cache clean, so
// WB + clean-before-present is the coherent zero-copy path), index 1 for
// Device-nGnRnE MMIO (strongly-ordered, non-cacheable), and index 2 reserved
// for Normal non-cacheable (write-combining / streaming DMA). Both the boot
// map (_start.S) and mmu_init must agree, so these are the single source.
#define MAIR_IDX_NORMAL_WB   0
#define MAIR_IDX_DEVICE      1
#define MAIR_IDX_NORMAL_NC   2

#define MAIR_ATTR_NORMAL_WB  0x44ull   // Normal WB RA WA cacheable
#define MAIR_ATTR_DEVICE     0x00ull   // Device-nGnRnE (strongly-ordered)
#define MAIR_ATTR_NORMAL_NC  0x33ull   // Normal non-cacheable (0b0011 inner+outer)

#define MAIR_VALUE ( \
    (MAIR_ATTR_NORMAL_WB << (8 * MAIR_IDX_NORMAL_WB)) | \
    (MAIR_ATTR_DEVICE    << (8 * MAIR_IDX_DEVICE))    | \
    (MAIR_ATTR_NORMAL_NC << (8 * MAIR_IDX_NORMAL_NC)) )

// A framebuffer VMO is Normal WB (index 0) and DMA-coherent: the kernel cache-
// cleans it before present so the device's DMA reads see the latest pixels.
#define VMO_ATTR_NORMAL_WB  MAIR_IDX_NORMAL_WB
#define VMO_ATTR_DEVICE     MAIR_IDX_DEVICE
#define VMO_ATTR_NORMAL_NC  MAIR_IDX_NORMAL_NC
#define VMO_FLAG_DMA_COHERENT (1u << 0)
#define VMO_FLAG_CACHEABLE     (1u << 1)

#ifdef MMU_HOST_TEST
#define PA_TO_KVA(pa)  ((void *)(uintptr_t)(pa))
#define KVA_TO_PA(kva) ((uint64_t)(uintptr_t)(kva))
#else
#define PA_TO_KVA(pa)  ((void *)((uint64_t)(pa) + KERNEL_VA_OFFSET))
#define KVA_TO_PA(kva) ((uint64_t)(kva) - KERNEL_VA_OFFSET)
#endif

// User VA layout (нижняя половина, TTBR0).
#define USER_CODE_BASE    0x0000000000010000ULL
#define USER_STACK_TOP    0x000000007FFFF000ULL
#define USER_STACK_SIZE   0x0000000000004000ULL   // 16 KB (4 страницы)

// Верхняя граница user VA. Всё, что выше — kernel VA (TTBR1).
#define USER_VA_LIMIT     0x0000800000000000ULL

// Heap user-задачи.
#define USER_HEAP_BASE    0x0000000001000000ULL   // 16 MB
#define USER_HEAP_MAX     0x0000000040000000ULL   // 1 GB (stack выше)

// Anonymous mmap arena: starts where the brk heap ends and grows upward,
// leaving a 1 MB guard below the user stack.
#define USER_MMAP_BASE    USER_HEAP_MAX
#define USER_MMAP_MAX     (USER_STACK_TOP - USER_STACK_SIZE - 0x100000ULL)

#define VM_READ  1u
#define VM_WRITE 2u
#define VM_EXEC  4u

// ---------- ASID (Address Space ID) ----------
// TCR_EL1.AS=1 (16-bit ASIDs) is used when ID_AA64MMFR0_EL1.ASIDBits says the
// PE supports it; otherwise the pool is the 8-bit 1..255. Value 0 is reserved
// for kernel tasks (TTBR0 points at the empty address space).
#define ASID_USER_FIRST  1
#define ASID_MAX         0xFFFF

// Выдать новый ASID. Возвращает 0, если пул исчерпан. ASID живых
// адресных пространств никогда не переиспользуется: тег, под которым
// предыдущий владелец ещё может наполнить TLB, нельзя отдавать другому.
uint16_t mmu_alloc_asid(void);
#ifdef MMU_HOST_TEST
// Test hooks: shrink the ASID space to force exhaustion and reset the pool.
void mmu_test_set_asid_limit(uint16_t max);
uint16_t mmu_test_asid_limit(void);
void mmu_test_reset_asids(void);
#endif
// После освобождения адресного пространства инвалидирует его TLB-записи
// и возвращает ASID в пул.
void mmu_release_asid(uint16_t asid);

// Установить TTBR0 для задачи с заданным ASID. Без TLB flush:
// записи TLB, помеченные этим ASID, остаются валидными.
void mmu_switch_ttbr0(uint64_t l0_pa, uint16_t asid);

// Invalidate one ASID's TLB entries across the inner-shareable CPU domain.
void mmu_flush_asid(uint16_t asid);

// Инициализация MMU.
void mmu_init(void);
// Switches a secondary CPU from the temporary boot map to the kernel map.
void mmu_init_secondary(void);

// Создаёт пустую L0 для user-задачи. Возвращает PA.
uint64_t mmu_create_user_as(void);
// Освобождает пользовательские таблицы страниц и отображённые страницы.
// Адресное пространство должно быть неактивно.
void mmu_destroy_user_as(uint64_t l0_pa, uint16_t asid);

// Count the resident 4 KiB user pages mapped in an address space (TTBR0 L0
// PA). Read-only telemetry helper for the System Monitor: it walks the user
// half of the tables and never allocates or modifies anything. Returns 0 for
// a kernel task (l0_pa == 0).
uint64_t mmu_user_mapped_pages(uint64_t l0_pa);

// Мапит одну 4 KB страницу в TTBR0 user-задачи.
// is_code=1 → RX (UXN=0, writable=0). is_code=0 → RW+UXN.
void mmu_map_user_page(uint64_t l0_pa, uint64_t va, uint64_t pa,
                       int is_code, uint16_t asid);

// prot: VM_READ | VM_WRITE | VM_EXEC. W^X: EXEC снимает WRITE.
int mmu_map_user_page_prot(uint64_t l0_pa, uint64_t va, uint64_t pa,
                           uint32_t prot, uint16_t asid);
// Change protection on an already-mapped user page. prot may be 0 (PROT_NONE:
// user access denied, kernel direct map unaffected). Returns 1 on success, 0 if
// the page is absent/COW-shared or the new protection violates W^X.
int mmu_protect_user_page(uint64_t l0_pa, uint64_t va, uint32_t prot,
                          uint16_t asid);
int mmu_unmap_user_page(uint64_t l0_pa, uint64_t va, uint16_t asid);
// Maps a writable page that remains shared and writable across COW fork.
int mmu_map_user_shared_page(uint64_t l0_pa, uint64_t va, uint64_t pa,
                             uint16_t asid);

// Map `len` bytes of device physical memory (MMIO) at `device_pa` into the
// user address space at `va` with device-memory attributes and no physical
// W^X tracking. For a driver task that holds a bounded CAP_TYPE_MMIO capability
// for the window (the capability gate is the caller's responsibility).
// Returns 1 on success, 0 on failure (nothing mapped).
int mmu_map_user_device(uint64_t l0_pa, uint64_t va, uint64_t device_pa,
                        uint64_t len, uint16_t asid);

int  mmu_pan_supported(void);
void mmu_pan_enable(void);
void mmu_pan_off(void);
void mmu_pan_on(void);

// Клонирует user AS: все валидные страницы из src_l0_pa копируются
// в новые физические страницы и мапятся в dst_l0_pa. Используется fork.
// Возвращает 1/0.
int mmu_clone_user_as(uint64_t src_l0_pa, uint64_t dst_l0_pa, uint16_t dst_asid);

// COW-клон: листовые страницы шарим (refcount++), промежуточные
// таблицы копируем. Обычные writable страницы становятся read-only; shared
// mappings остаются writable в обоих адресных пространствах.
//
// src_asid и dst_asid нужны, чтобы инвалидировать TLB **обоих**
// процессов: после клона COW PTE родителя стали RO, но его TLB
// ещё помнит RW — без flush родитель писал бы в общую страницу
// без fault'а.
int mmu_clone_user_as_cow(uint64_t src_l0_pa, uint16_t src_asid,
                          uint64_t dst_l0_pa, uint16_t dst_asid);

// Обработчик Data Abort (write на shared RO page).
//   ttbr0_pa — AS задачи
//   asid     — ASID задачи
//   va       — fault-адрес (FAR_EL1)
// Возврат 1, если страница разрешена (можно retry). 0 — не COW.
int mmu_cow_fault(uint64_t ttbr0_pa, uint16_t asid, uint64_t va);
// True when `va` is mapped writable (COW pages still count as read-only).
int mmu_user_page_writable(uint64_t ttbr0_pa, uint64_t va);

uint64_t mmu_get_empty_l0_pa(void);

#endif