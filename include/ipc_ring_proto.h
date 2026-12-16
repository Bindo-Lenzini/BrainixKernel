// BrainixKernel — ipc_ring_proto.h
//
// Shared-memory SPSC (single-producer / single-consumer) zero-copy IPC ring
// layout and lock-free user-space helpers. The ring is a contiguous region of
// pinned physical pages mapped into both endpoint owners' address spaces:
//
//   page 0            : ipc_ring_hdr_t (control fields + slot descriptors)
//   pages 1..N        : fixed-size payload slots (entries * slot_size bytes)
//
// The producer writes payload bytes directly into a slot in shared memory and
// publishes a descriptor by advancing `head` with a release store. The
// consumer observes `head` with an acquire load, reads the payload directly
// from its mapping, and advances `tail` with a release store. The kernel never
// copies payload bytes on the data path; it only validates capabilities,
// installs/removes mappings, and delivers doorbell wakeups.
//
// Control fields are cache-line separated where it matters: `head` is written
// only by the producer, `tail` only by the consumer, and both are accessed
// with C11/Clang __atomic builtins so the SPSC protocol is correct on SMP.

#ifndef BRAINIX_IPC_RING_PROTO_H
#define BRAINIX_IPC_RING_PROTO_H

#include <stdint.h>

#define IPC_RING_PAGE_SIZE       4096u
#define IPC_RING_MAGIC           0x424B52494E473031ULL  // "BKRING01"
#define IPC_RING_VERSION         1u
#define IPC_RING_MAX_ENTRIES     64u
#define IPC_RING_MAX_SLOT_SIZE   (1024u * 1024u)
#define IPC_RING_MAX_TOTAL_LEN   (16u * 1024u * 1024u)

#define IPC_RING_ROLE_PRODUCER   0u
#define IPC_RING_ROLE_CONSUMER   1u

#define IPC_RING_INFO_PEER_CLOSED (1u << 0)

typedef struct {
    uint32_t len;       // payload length in bytes (<= slot_size)
    uint32_t flags;     // reserved (0)
    uint64_t seq;       // publish sequence (head value after publish)
} ipc_ring_desc_t;

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t entries;
    uint32_t slot_size;
    uint32_t data_offset;      // byte offset from mapping base to payload data
    uint64_t total_len;        // total mapped bytes (header page + data pages)
    uint64_t data_len;         // entries * slot_size
    uint64_t head;             // producer-published count (producer writes)
    uint64_t tail;             // consumer-published count (consumer writes)
    uint64_t doorbell;         // incremented by SYS_IPC_RING_NOTIFY
    uint32_t producer_closed;  // 1 after the producer end is closed
    uint32_t consumer_closed;  // 1 after the consumer end is closed
    uint64_t reserved0;
    uint64_t reserved1;
    uint64_t reserved2;
    uint64_t reserved3;
    ipc_ring_desc_t desc[IPC_RING_MAX_ENTRIES];
} ipc_ring_hdr_t;

_Static_assert(sizeof(ipc_ring_hdr_t) <= IPC_RING_PAGE_SIZE,
               "ipc_ring_hdr_t must fit in the control page");

// Kernel/user ABI for SYS_IPC_RING_INFO.
typedef struct {
    uint64_t total_len;
    uint32_t entries;
    uint32_t slot_size;
    uint32_t role;       // IPC_RING_ROLE_PRODUCER / IPC_RING_ROLE_CONSUMER
    uint32_t flags;      // IPC_RING_INFO_*
    uint64_t doorbell;
} ipc_ring_info_t;

// Ticket returned by ipc_ring_producer_begin() and passed to publish().
typedef struct {
    uint64_t head;
    uint32_t slot;
} ipc_ring_ticket_t;

static inline ipc_ring_hdr_t *ipc_ring_header(void *mapping) {
    return (ipc_ring_hdr_t *)mapping;
}

static inline uint8_t *ipc_ring_slot_ptr(void *mapping, uint32_t slot) {
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)mapping;
    return (uint8_t *)mapping + h->data_offset +
           (uint64_t)slot * (uint64_t)h->slot_size;
}

// Producer: reserve the next free slot. Returns 1 and fills *t and *out_payload
// if the ring has space, 0 if full (or if the shared header is corrupt).
static inline int ipc_ring_producer_begin(void *mapping, ipc_ring_ticket_t *t,
                                          uint8_t **out_payload) {
    if (!mapping || !t || !out_payload) return 0;
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)mapping;
    uint64_t head = __atomic_load_n(&h->head, __ATOMIC_RELAXED);
    uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE);
    uint32_t entries = h->entries;
    uint32_t slot_size = h->slot_size;
    if (entries == 0 || entries > IPC_RING_MAX_ENTRIES || slot_size == 0 ||
        slot_size > IPC_RING_MAX_SLOT_SIZE ||
        h->data_offset != IPC_RING_PAGE_SIZE)
        return 0;
    if (head < tail || head - tail >= entries) return 0;
    uint32_t slot = (uint32_t)(head % entries);
    t->head = head;
    t->slot = slot;
    *out_payload = (uint8_t *)mapping + h->data_offset +
                   (uint64_t)slot * (uint64_t)slot_size;
    return 1;
}

// Producer: publish the reserved slot after filling its payload. The store to
// `head` is release so the descriptor and payload writes are visible to the
// consumer before it observes the new head. Returns 1 on success.
static inline int ipc_ring_producer_publish(void *mapping,
                                            const ipc_ring_ticket_t *t,
                                            uint32_t len) {
    if (!mapping || !t) return 0;
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)mapping;
    if (h->slot_size == 0 || len > h->slot_size || t->slot >= IPC_RING_MAX_ENTRIES)
        return 0;
    ipc_ring_desc_t *d = &h->desc[t->slot];
    d->len = len;
    d->flags = 0;
    d->seq = t->head + 1;
    __atomic_store_n(&h->head, t->head + 1, __ATOMIC_RELEASE);
    return 1;
}

// Consumer: inspect the next published slot without consuming it. Returns 1
// and fills the payload pointer, length and tail ticket; 0 if empty.
static inline int ipc_ring_consumer_begin(void *mapping, uint32_t *out_len,
                                          const uint8_t **out_payload,
                                          uint64_t *out_tail) {
    if (!mapping || !out_len || !out_payload || !out_tail) return 0;
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)mapping;
    uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
    uint64_t head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
    uint32_t entries = h->entries;
    uint32_t slot_size = h->slot_size;
    if (entries == 0 || entries > IPC_RING_MAX_ENTRIES || slot_size == 0 ||
        slot_size > IPC_RING_MAX_SLOT_SIZE ||
        h->data_offset != IPC_RING_PAGE_SIZE)
        return 0;
    if (head == tail || head < tail || head - tail > entries) return 0;
    uint32_t slot = (uint32_t)(tail % entries);
    uint32_t len = h->desc[slot].len;
    if (len > slot_size) len = slot_size;   // defensive clamp
    *out_len = len;
    *out_tail = tail;
    *out_payload = (const uint8_t *)mapping + h->data_offset +
                   (uint64_t)slot * (uint64_t)slot_size;
    return 1;
}

// Consumer: release the slot inspected by ipc_ring_consumer_begin(). The store
// to `tail` is release so the payload reads complete before the producer can
// reuse the slot.
static inline void ipc_ring_consumer_commit(void *mapping, uint64_t tail) {
    if (!mapping) return;
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)mapping;
    __atomic_store_n(&h->tail, tail + 1, __ATOMIC_RELEASE);
}

#endif // BRAINIX_IPC_RING_PROTO_H
