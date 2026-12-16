// tests/ipc_ring_test.c
//
// Host harness for the zero-copy IPC ring channel subsystem (Roadmap 2.0 item
// 1: src/ipc_ring.c, include/ipc_ring_proto.h, src/cap.c). Exercises the
// CAP_TYPE_IPC_RING capability gate (type, rights/role, owner CSpace, bounded
// range, lifetime), create validation and page accounting, cross-CSpace
// endpoint isolation, mapping protection (control RW both ends, data RW
// producer / read-only consumer), the lock-free SPSC protocol over shared
// memory (no kernel payload copy), doorbell/notify and wait-probe readiness
// (AGAIN/READY/ECLOSED/EPROTO), revoke/delete/purge teardown (EOF/closed,
// windows unmapped, pages freed only when both ends are gone), a same-CSpace
// ring (the user syscall shape), a multi-threaded concurrent create/map/destroy
// stress, and a real two-thread SPSC zero-copy streaming stress.
//
// Built with -DIPC_RING_HOST_TEST -DMMU_HOST_TEST -DSTANDALONE and run by
// `make ipc-ring-stress`. The default (libFuzzer) mode drives the kernel API
// state machine with randomized operations and checks the ring/mapping/page
// accounting invariants after every step; run by `make ipc-ring-fuzz`.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

// Host libc yield (not the kernel sched.h, which src/ would shadow).
extern int sched_yield(void);

#include "cap.h"
#include "mmu.h"
#include "ipc_ring.h"

#define PROD_VA   0x0000000040000000ULL
#define CONS_VA   0x0000000050000000ULL
#define TEST_AS   0x0000000080000000ULL
#define TEST_ASID 1

#ifdef STANDALONE
static int g_failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    } else {
        printf("PASS: %s\n", msg);
    }
}

// ---------------------------------------------------------------------------
// Create validation, capability minting/gating, ring table exhaustion
// ---------------------------------------------------------------------------
static void test_create_and_validation(void) {
    cspace_t cs;
    cspace_init(&cs);
    ipc_ring_test_reset();

    uint32_t p = 0, c = 0;
    check(ipc_ring_create(NULL, &cs, 4, 1024, &p, &c) == IPC_RING_EINVAL,
          "create rejects NULL producer CSpace");
    check(ipc_ring_create(&cs, NULL, 4, 1024, &p, &c) == IPC_RING_EINVAL,
          "create rejects NULL consumer CSpace");
    check(ipc_ring_create(&cs, &cs, 4, 1024, NULL, &c) == IPC_RING_EINVAL,
          "create rejects NULL producer out pointer");
    check(ipc_ring_create(&cs, &cs, 4, 1024, &p, NULL) == IPC_RING_EINVAL,
          "create rejects NULL consumer out pointer");
    check(ipc_ring_create(&cs, &cs, 0, 1024, &p, &c) == IPC_RING_EBIG,
          "create rejects zero entries");
    check(ipc_ring_create(&cs, &cs, IPC_RING_MAX_ENTRIES + 1, 1024,
                          &p, &c) == IPC_RING_EBIG,
          "create rejects entries above max");
    check(ipc_ring_create(&cs, &cs, 4, 0, &p, &c) == IPC_RING_EBIG,
          "create rejects zero slot size");
    check(ipc_ring_create(&cs, &cs, 4, IPC_RING_MAX_SLOT_SIZE + 1,
                          &p, &c) == IPC_RING_EBIG,
          "create rejects slot size above max");
    check(ipc_ring_create(&cs, &cs, IPC_RING_MAX_ENTRIES,
                          IPC_RING_MAX_SLOT_SIZE, &p, &c) == IPC_RING_EBIG,
          "create rejects total length above max");
    check(ipc_ring_test_active() == 0, "rejected creates leave no ring active");
    check(ipc_ring_test_alloc_regions() == 0,
          "rejected creates leak no page regions");
    check(ipc_ring_test_alloc_pages() == 0,
          "rejected creates leak no pages");
    check(cs.used == 0, "rejected creates mint no capabilities");

    // Valid ring: 4 slots x 4096 bytes = 1 control page + 4 data pages.
    const uint32_t entries = 4, slot_size = 4096;
    const uint64_t total = IPC_RING_PAGE_SIZE +
                           (uint64_t)entries * slot_size;
    check(ipc_ring_create(&cs, &cs, entries, slot_size, &p, &c) ==
          IPC_RING_OK, "create valid ring");
    check(p < CSPACE_SIZE && c < CSPACE_SIZE && p != c,
          "create returns two distinct cap slots");

    cap_t pc, cc;
    check(cap_lookup(&cs, p, &pc) == 0 && cap_lookup(&cs, c, &cc) == 0,
          "minted endpoint capabilities are live");
    check(pc.type == CAP_TYPE_IPC_RING && cc.type == CAP_TYPE_IPC_RING,
          "endpoint capabilities have CAP_TYPE_IPC_RING");
    check(pc.rights == (CAP_RIGHT_WRITE | CAP_RIGHT_REVOKE),
          "producer capability is WRITE|REVOKE");
    check(cc.rights == (CAP_RIGHT_READ | CAP_RIGHT_REVOKE),
          "consumer capability is READ|REVOKE");
    check(pc.object_ptr != 0 && pc.object_ptr == cc.object_ptr,
          "both endpoints share one ring object id");
    check(pc.range_len == total && cc.range_len == total,
          "endpoint capabilities carry the ring total length");
    check(ipc_ring_test_active() == 1, "one ring is active");
    check(ipc_ring_test_alloc_regions() == 1, "one ring page region live");
    check(ipc_ring_test_alloc_pages() == 5,
          "ring allocated control page + 4 data pages");
    check(ipc_ring_test_mapped_regions() == 0,
          "create installs no user mappings");

    // Capabilities are leaves (no DERIVE) so endpoints cannot be duplicated.
    uint32_t derived = 0;
    check(cap_derive(&cs, p, CAP_RIGHT_WRITE, &derived) != 0,
          "producer capability cannot be derived");
    check(cap_derive(&cs, c, CAP_RIGHT_READ, &derived) != 0,
          "consumer capability cannot be derived");

    // Info reports role, geometry and peer state without exposing internals.
    ipc_ring_info_t info;
    check(ipc_ring_info(&cs, p, &info) == IPC_RING_OK &&
          info.role == IPC_RING_ROLE_PRODUCER &&
          info.entries == entries && info.slot_size == slot_size &&
          info.total_len == total && info.flags == 0 &&
          info.doorbell == 0,
          "producer info matches ring geometry");
    check(ipc_ring_info(&cs, c, &info) == IPC_RING_OK &&
          info.role == IPC_RING_ROLE_CONSUMER &&
          info.flags == 0, "consumer info reports consumer role");
    check(ipc_ring_info(&cs, CSPACE_SIZE, &info) == IPC_RING_EPERM,
          "info rejects out-of-range cap index");
    check(ipc_ring_info(NULL, p, &info) == IPC_RING_EINVAL,
          "info rejects NULL CSpace");

    // A free slot is ENOENT; a live cap of another type is EPERM.
    uint32_t free_slot = CSPACE_SIZE - 1;
    cap_t tmp;
    check(cap_lookup(&cs, free_slot, &tmp) != 0, "chosen free slot is free");
    check(ipc_ring_info(&cs, free_slot, &info) == IPC_RING_ENOENT,
          "info rejects dead/free slot");
    uint32_t other = 0;
    check(cspace_insert(&cs, CAP_TYPE_SERVICE, 0, CAP_RIGHT_READ, &other) == 0,
          "mint a non-ring capability");
    check(ipc_ring_info(&cs, other, &info) == IPC_RING_EPERM,
          "info rejects non-ring capability type");

    // Ambiguous rights (READ|WRITE) do not identify a role and are rejected
    // by every ring operation.
    uint32_t amb = 0;
    check(cspace_insert_ranged(&cs, CAP_TYPE_IPC_RING, pc.object_ptr, total,
                               CAP_RIGHT_READ | CAP_RIGHT_WRITE |
                                   CAP_RIGHT_REVOKE, &amb) == 0,
          "mint an ambiguous-rights ring cap for gate testing");
    uint64_t out_va = 0;
    ipc_ring_ticket_t ticket;
    uint8_t *begun = NULL;
    (void)ticket; (void)begun;
    check(ipc_ring_info(&cs, amb, &info) == IPC_RING_EPERM,
          "info rejects ambiguous endpoint rights");
    check(ipc_ring_map(&cs, amb, PROD_VA, TEST_AS, TEST_ASID, &out_va) ==
          IPC_RING_EPERM, "map rejects ambiguous endpoint rights");
    check(ipc_ring_notify(&cs, amb) == IPC_RING_EPERM,
          "notify rejects ambiguous endpoint rights");
    check(ipc_ring_wait_probe(&cs, amb) == IPC_RING_EPERM,
          "wait probe rejects ambiguous endpoint rights");
    check(ipc_ring_destroy(&cs, amb) == IPC_RING_EPERM,
          "destroy rejects ambiguous endpoint rights");

    // Bounded-resource capability validation covers CAP_TYPE_IPC_RING.
    cspace_t tcs;
    cspace_init(&tcs);
    svc_cap_entry_t bad = { CAP_TYPE_IPC_RING, 1234, 0,
                            CAP_RIGHT_READ | CAP_RIGHT_REVOKE };
    check(cap_mint_template(&tcs, &bad, 1) != 0,
          "cap_mint_template rejects zero-range IPC ring cap");
    uint32_t bad_slot = 0;
    check(cspace_insert_ranged(&tcs, CAP_TYPE_IPC_RING, 1234, 0,
                               CAP_RIGHT_READ | CAP_RIGHT_REVOKE,
                               &bad_slot) != 0,
          "cspace_insert_ranged rejects zero-range IPC ring cap");
    svc_cap_entry_t good = { CAP_TYPE_IPC_RING, 1234, 4096,
                             CAP_RIGHT_READ | CAP_RIGHT_REVOKE };
    check(cap_mint_template(&tcs, &good, 1) == 0,
          "cap_mint_template accepts bounded IPC ring cap");
    cspace_destroy(&tcs);

    check(ipc_ring_destroy(&cs, p) == IPC_RING_OK,
          "destroy producer endpoint");
    check(ipc_ring_info(&cs, c, &info) == IPC_RING_OK &&
          (info.flags & IPC_RING_INFO_PEER_CLOSED),
          "consumer observes peer closed after producer destroy");
    check(ipc_ring_test_active() == 1 && ipc_ring_test_alloc_regions() == 1,
          "ring pages stay alive while consumer endpoint remains");
    check(ipc_ring_destroy(&cs, c) == IPC_RING_OK,
          "destroy consumer endpoint");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0,
          "ring pages freed once both endpoints are closed");
    check(ipc_ring_destroy(&cs, p) == IPC_RING_ENOENT,
          "destroy rejects already revoked endpoint");
    check(ipc_ring_destroy(&cs, CSPACE_SIZE) == IPC_RING_EPERM,
          "destroy rejects out-of-range cap index");

    ipc_ring_test_reset();
    cspace_destroy(&cs);
}

static void test_ring_table_exhaustion(void) {
    cspace_t cs;
    cspace_init(&cs);
    ipc_ring_test_reset();

    uint32_t pcaps[IPC_RING_MAX], ccaps[IPC_RING_MAX];
    int made = 0;
    for (int i = 0; i < IPC_RING_MAX; i++) {
        if (ipc_ring_create(&cs, &cs, 2, 1024,
                            &pcaps[i], &ccaps[i]) != IPC_RING_OK) {
            check(0, "create ring up to table capacity");
            break;
        }
        made++;
    }
    check(made == IPC_RING_MAX, "created IPC_RING_MAX rings");
    check(ipc_ring_test_active() == IPC_RING_MAX,
          "ring table is full");
    check(ipc_ring_test_alloc_regions() == IPC_RING_MAX,
          "one region per live ring");
    uint32_t over_p = 0, over_c = 0;
    check(ipc_ring_create(&cs, &cs, 2, 1024, &over_p, &over_c) ==
          IPC_RING_EBUSY, "create fails with EBUSY when table is full");
    check(ipc_ring_test_alloc_regions() == IPC_RING_MAX &&
          ipc_ring_test_alloc_pages() > 0,
          "failed create leaks no pages while table full");
    // Free one ring (both endpoints), then create again in the freed slot.
    check(ipc_ring_destroy(&cs, pcaps[0]) == IPC_RING_OK &&
          ipc_ring_destroy(&cs, ccaps[0]) == IPC_RING_OK,
          "destroy one ring to free a table slot");
    check(ipc_ring_test_active() == IPC_RING_MAX - 1,
          "freed ring slot released");
    uint32_t np = 0, nc = 0;
    check(ipc_ring_create(&cs, &cs, 2, 1024, &np, &nc) == IPC_RING_OK,
          "create reuses the freed ring slot");
    check(ipc_ring_test_active() == IPC_RING_MAX,
          "ring table full again");
    for (int i = 1; i < IPC_RING_MAX; i++) {
        ipc_ring_destroy(&cs, pcaps[i]);
        ipc_ring_destroy(&cs, ccaps[i]);
    }
    ipc_ring_destroy(&cs, np);
    ipc_ring_destroy(&cs, nc);
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0,
          "all ring pages freed after table drain");
    ipc_ring_test_reset();
    cspace_destroy(&cs);
}

// ---------------------------------------------------------------------------
// Cross-CSpace creation, owner isolation, protections, zero-copy SPSC protocol
// ---------------------------------------------------------------------------
static void test_cross_cspace_map_and_protocol(void) {
    cspace_t pcs, ccs;
    cspace_init(&pcs);
    cspace_init(&ccs);
    ipc_ring_test_reset();

    const uint32_t entries = 4, slot_size = 4096;
    const uint64_t total = IPC_RING_PAGE_SIZE +
                           (uint64_t)entries * slot_size;
    uint32_t pcap = 0, ccap = 0;
    check(ipc_ring_create(&pcs, &ccs, entries, slot_size,
                          &pcap, &ccap) == IPC_RING_OK,
          "create cross-CSpace ring");

    // A forked copy of the producer CSpace holds a copy of the endpoint cap,
    // but the owner check denies mapping/operating the real endpoint.
    cspace_t clone;
    cspace_init(&clone);
    check(cspace_copy(&clone, &pcs) == 0, "copy producer CSpace");
    uint64_t out_va = 0;
    ipc_ring_info_t info;
    check(ipc_ring_map(&clone, pcap, PROD_VA + 0x200000, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_ENOENT,
          "copied CSpace cannot map another owner's endpoint");
    check(ipc_ring_info(&clone, pcap, &info) == IPC_RING_ENOENT,
          "copied CSpace cannot query another owner's endpoint");
    check(ipc_ring_notify(&clone, pcap) == IPC_RING_ENOENT,
          "copied CSpace cannot ring another owner's doorbell");
    check(ipc_ring_wait_probe(&clone, pcap) == IPC_RING_ENOENT,
          "copied CSpace cannot wait on another owner's endpoint");
    check(ipc_ring_destroy(&clone, pcap) == IPC_RING_OK,
          "copied CSpace can revoke its local copy");
    check(ipc_ring_purge_cspace(&clone) == 0,
          "purge of copied CSpace touches no real endpoint");
    check(ipc_ring_test_active() == 1 &&
          ipc_ring_info(&pcs, pcap, &info) == IPC_RING_OK &&
          info.flags == 0,
          "copy revoke/purge leaves the real endpoint live and open");
    cspace_destroy(&clone);

    // Map argument validation.
    check(ipc_ring_map(&pcs, pcap, PROD_VA + 1, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_EINVAL,
          "map rejects misaligned VA");
    check(ipc_ring_map(&pcs, pcap, 0, TEST_AS, TEST_ASID, &out_va) ==
          IPC_RING_EINVAL, "map rejects VA below USER_CODE_BASE");
    check(ipc_ring_map(&pcs, pcap, USER_VA_LIMIT, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_EINVAL,
          "map rejects VA at USER_VA_LIMIT");
    check(ipc_ring_map(&pcs, pcap, USER_VA_LIMIT - 0x1000, TEST_AS,
                       TEST_ASID, &out_va) == IPC_RING_EBIG,
          "map rejects ring extending past USER_VA_LIMIT");
    check(ipc_ring_map(&pcs, pcap, PROD_VA, 0, TEST_ASID, &out_va) ==
          IPC_RING_EINVAL, "map rejects zero ttbr0_pa");
    check(ipc_ring_map(NULL, pcap, PROD_VA, TEST_AS, TEST_ASID, &out_va) ==
          IPC_RING_EINVAL, "map rejects NULL CSpace");
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID, NULL) ==
          IPC_RING_EINVAL, "map rejects NULL out_va");
    uint32_t unused = CSPACE_SIZE - 1;
    cap_t tmp;
    check(cap_lookup(&pcs, unused, &tmp) != 0, "unused slot is free in pcs");
    check(ipc_ring_map(&pcs, unused, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_ENOENT,
          "map rejects free cap slot");
    check(ipc_ring_test_mapped_regions() == 0,
          "failed maps install no windows");

    // Valid maps: producer RW window, consumer R-only data window.
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK && out_va == PROD_VA,
          "map producer endpoint");
    check(ipc_ring_map(&ccs, ccap, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK && out_va == CONS_VA,
          "map consumer endpoint");
    check(ipc_ring_test_mapped_regions() == 2,
          "two endpoint windows mapped");
    check(ipc_ring_map(&pcs, pcap, PROD_VA + 0x100000, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_EBUSY,
          "map rejects mapping one endpoint twice");
    check(ipc_ring_map(&pcs, pcap, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_EBUSY,
          "second map of mapped endpoint is EBUSY regardless of VA");
    check(ipc_ring_test_mapped_regions() == 2,
          "rejected duplicate maps add no window");

    uint32_t prot = 0;
    check(ipc_ring_test_map_prot(PROD_VA, &prot) &&
          prot == (VM_READ | VM_WRITE),
          "producer control page mapped RW");
    check(ipc_ring_test_map_prot(PROD_VA + IPC_RING_PAGE_SIZE, &prot) &&
          prot == (VM_READ | VM_WRITE),
          "producer data page mapped RW");
    check(ipc_ring_test_map_prot(CONS_VA, &prot) &&
          prot == (VM_READ | VM_WRITE),
          "consumer control page mapped RW (tail update)");
    check(ipc_ring_test_map_prot(CONS_VA + IPC_RING_PAGE_SIZE, &prot) &&
          prot == VM_READ,
          "consumer data page mapped read-only");

    void *pp = ipc_ring_test_map_ptr(PROD_VA);
    void *cp = ipc_ring_test_map_ptr(CONS_VA);
    check(pp != NULL && cp != NULL, "mapped windows resolve to backing memory");
    check(pp == cp, "both endpoints alias the same pinned ring pages");
    ipc_ring_hdr_t *ph = ipc_ring_header(pp);
    check(ph->magic == IPC_RING_MAGIC && ph->version == IPC_RING_VERSION,
          "shared header carries magic and version");
    check(ph->entries == entries && ph->slot_size == slot_size &&
          ph->data_offset == IPC_RING_PAGE_SIZE &&
          ph->total_len == total &&
          ph->data_len == (uint64_t)entries * slot_size,
          "shared header geometry matches creation parameters");
    check(ph->head == 0 && ph->tail == 0 && ph->doorbell == 0 &&
          ph->producer_closed == 0 && ph->consumer_closed == 0,
          "shared header initialized cleanly");

    // Zero-copy: producer writes payload directly into the shared slot; the
    // consumer reads the exact same bytes through its own mapping.
    ipc_ring_ticket_t t;
    uint8_t *slot = NULL;
    check(ipc_ring_producer_begin(pp, &t, &slot) == 1 &&
          slot != NULL && t.head == 0 && t.slot == 0 &&
          slot == (uint8_t *)pp + IPC_RING_PAGE_SIZE,
          "producer reserves the first slot at the data offset");
    for (uint32_t i = 0; i < slot_size; i++)
        slot[i] = (uint8_t)(i * 13u + 7u);
    check(ipc_ring_producer_publish(pp, &t, slot_size) == 1,
          "producer publishes a full-slot descriptor");
    check(ipc_ring_producer_publish(pp, &t, slot_size + 1) == 0,
          "publish rejects payload larger than slot_size");
    check(ph->head == 1 && ph->desc[0].len == slot_size &&
          ph->desc[0].seq == 1,
          "publish advances head and records descriptor");

    uint32_t len = 0;
    const uint8_t *payload = NULL;
    uint64_t tail = 0;
    check(ipc_ring_consumer_begin(cp, &len, &payload, &tail) == 1 &&
          len == slot_size && tail == 0 &&
          payload == slot + 0,
          "consumer observes the published slot via shared mapping");
    check(payload == slot,
          "consumer payload pointer aliases producer slot (zero kernel copy)");
    int bytes_ok = 1;
    for (uint32_t i = 0; i < slot_size; i++) {
        if (payload[i] != (uint8_t)(i * 13u + 7u)) {
            bytes_ok = 0;
            break;
        }
    }
    check(bytes_ok, "zero-copy payload round-trips byte-for-byte");
    ipc_ring_consumer_commit(cp, tail);
    check(ph->tail == 1, "consumer commit advances tail");
    check(ipc_ring_consumer_begin(cp, &len, &payload, &tail) == 0,
          "consumer begin reports empty after commit");

    // Fill the ring and verify SPSC full/readiness semantics. The ring is
    // empty at index 1 (head == tail == 1 after the first message), so it
    // takes `entries` new publishes to fill all slots.
    for (uint32_t m = 1; m <= entries; m++) {
        uint8_t *p2 = NULL;
        ipc_ring_ticket_t t2;
        if (ipc_ring_producer_begin(pp, &t2, &p2) != 1) {
            check(0, "producer fills remaining slots");
            break;
        }
        p2[0] = (uint8_t)(0xA0u + m);
        p2[1] = (uint8_t)(0x50u + m);
        if (ipc_ring_producer_publish(pp, &t2, 2) != 1) {
            check(0, "producer publishes remaining slots");
            break;
        }
    }
    check(ph->head == entries + 1 && ph->tail == 1, "ring is full");
    ipc_ring_ticket_t full_t;
    uint8_t *full_p = NULL;
    check(ipc_ring_producer_begin(pp, &full_t, &full_p) == 0,
          "producer begin reports full ring");
    check(ipc_ring_wait_probe(&pcs, pcap) == IPC_RING_AGAIN,
          "producer wait probe returns AGAIN when full");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_READY,
          "consumer wait probe returns READY when data queued");
    for (uint32_t m = 1; m <= entries; m++) {
        if (ipc_ring_consumer_begin(cp, &len, &payload, &tail) != 1 ||
            len != 2 || payload[0] != (uint8_t)(0xA0u + m) ||
            payload[1] != (uint8_t)(0x50u + m)) {
            check(0, "consumer drains queued slots in order");
            break;
        }
        ipc_ring_consumer_commit(cp, tail);
    }
    check(ph->head == entries + 1 && ph->tail == entries + 1,
          "ring drained");
    check(ipc_ring_wait_probe(&pcs, pcap) == IPC_RING_READY,
          "producer wait probe returns READY after drain");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_AGAIN,
          "consumer wait probe returns AGAIN when empty and peer open");

    // Ring wraps around slot index modulo entries.
    uint8_t *wrapped = NULL;
    ipc_ring_ticket_t wt;
    uint32_t wrap_slot = (entries + 1u) % entries;
    check(ipc_ring_producer_begin(pp, &wt, &wrapped) == 1 &&
          wt.slot == wrap_slot && wt.head == entries + 1,
          "producer wraps slot index modulo entries");
    wrapped[0] = 0x77;
    check(ipc_ring_producer_publish(pp, &wt, 1) == 1 &&
          ph->head == entries + 2 &&
          ph->desc[wrap_slot].len == 1 &&
          ph->desc[wrap_slot].seq == entries + 2,
          "wrapped publish updates reusable slot descriptor");
    check(ipc_ring_consumer_begin(cp, &len, &payload, &tail) == 1 &&
          len == 1 && payload[0] == 0x77 && payload == wrapped,
          "consumer reads wrapped slot");
    ipc_ring_consumer_commit(cp, tail);

    // Doorbell: notify increments shared counter and info mirrors it.
    check(ipc_ring_notify(&pcs, pcap) == IPC_RING_OK,
          "notify on producer endpoint succeeds");
    check(ph->doorbell == 1 &&
          ipc_ring_info(&ccs, ccap, &info) == IPC_RING_OK &&
          info.doorbell == 1, "doorbell visible to peer and via info");
    check(ipc_ring_notify(&ccs, ccap) == IPC_RING_OK &&
          ph->doorbell == 2, "notify from consumer endpoint increments doorbell");
    check(ipc_ring_notify(&pcs, unused) == IPC_RING_ENOENT,
          "notify rejects dead/free slot");

    // Corrupt queue indices: wait probe reports EPROTO instead of trusting
    // shared-memory fields. Restore clean indices afterwards.
    __atomic_store_n(&ph->head, 2, __ATOMIC_RELEASE);
    __atomic_store_n(&ph->tail, 3, __ATOMIC_RELEASE);
    check(ipc_ring_wait_probe(&pcs, pcap) == IPC_RING_EPROTO,
          "producer wait probe rejects tail > head");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_EPROTO,
          "consumer wait probe rejects tail > head");
    __atomic_store_n(&ph->head, 10, __ATOMIC_RELEASE);
    __atomic_store_n(&ph->tail, 0, __ATOMIC_RELEASE);
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_EPROTO,
          "wait probe rejects head - tail > entries");
    __atomic_store_n(&ph->head, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ph->tail, 0, __ATOMIC_RELEASE);
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_AGAIN,
          "wait probe recovers once indices are valid again");

    // Explicit unmap and remap; remap after unmap is allowed.
    check(ipc_ring_unmap(&pcs, PROD_VA) == IPC_RING_OK,
          "unmap producer window explicitly");
    check(ipc_ring_test_map_ptr(PROD_VA) == NULL,
          "unmapped producer VA no longer resolves");
    check(ipc_ring_test_mapped_regions() == 1,
          "unmap drops one window");
    check(ipc_ring_unmap(&pcs, PROD_VA) == IPC_RING_ENOENT,
          "unmap unknown VA rejected");
    check(ipc_ring_unmap(&ccs, PROD_VA) == IPC_RING_ENOENT,
          "non-owner CSpace cannot unmap producer window");
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "endpoint can be remapped after unmap");

    // Peer close with a queued message: consumer drains first, then EOF.
    uint8_t *last = NULL;
    ipc_ring_ticket_t lt;
    check(ipc_ring_producer_begin(pp, &lt, &last) == 1,
          "producer reserves slot before close");
    last[0] = 0x5A;
    last[1] = 0xA5;
    check(ipc_ring_producer_publish(pp, &lt, 2) == 1,
          "producer publishes message before close");
    check(ipc_ring_unmap(&pcs, PROD_VA) == IPC_RING_OK,
          "unmap producer before destroy");
    check(ipc_ring_destroy(&pcs, pcap) == IPC_RING_OK,
          "destroy producer endpoint");
    check(ipc_ring_test_map_ptr(PROD_VA) == NULL &&
          ipc_ring_test_mapped_regions() == 1,
          "producer destroy leaves only consumer window mapped");
    check(ipc_ring_info(&pcs, pcap, &info) == IPC_RING_ENOENT,
          "destroyed producer capability is dead");
    check(ipc_ring_info(&ccs, ccap, &info) == IPC_RING_OK &&
          (info.flags & IPC_RING_INFO_PEER_CLOSED),
          "consumer info reports peer closed");
    ipc_ring_hdr_t *ch = ipc_ring_header(cp);
    check(ch->producer_closed == 1 && ch->consumer_closed == 0,
          "shared header marks producer closed for the peer");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_READY,
          "consumer wait probe still READY while queued data remains");
    check(ipc_ring_consumer_begin(cp, &len, &payload, &tail) == 1 &&
          len == 2 && payload[0] == 0x5A && payload[1] == 0xA5,
          "consumer drains queued data after peer close");
    ipc_ring_consumer_commit(cp, tail);
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_ECLOSED,
          "consumer wait probe reports ECLOSED after drain");
    check(ipc_ring_destroy(&ccs, ccap) == IPC_RING_OK,
          "destroy consumer endpoint");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "ring pages and windows freed when both ends closed");

    ipc_ring_test_reset();
    cspace_destroy(&pcs);
    cspace_destroy(&ccs);
}

// ---------------------------------------------------------------------------
// Producer observes ECLOSED when the consumer end is gone (even if full)
// ---------------------------------------------------------------------------
static void test_producer_eof_and_full_close(void) {
    cspace_t pcs, ccs;
    cspace_init(&pcs);
    cspace_init(&ccs);
    ipc_ring_test_reset();

    uint32_t pcap = 0, ccap = 0;
    check(ipc_ring_create(&pcs, &ccs, 2, 64, &pcap, &ccap) == IPC_RING_OK,
          "create ring for producer EOF test");
    uint64_t out_va = 0;
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "map producer for EOF test");
    void *pp = ipc_ring_test_map_ptr(PROD_VA);
    ipc_ring_ticket_t t;
    uint8_t *slot = NULL;
    for (int i = 0; i < 2; i++) {
        if (ipc_ring_producer_begin(pp, &t, &slot) != 1) {
            check(0, "producer fills ring before peer close");
            break;
        }
        slot[0] = (uint8_t)i;
        ipc_ring_producer_publish(pp, &t, 1);
    }
    check(ipc_ring_wait_probe(&pcs, pcap) == IPC_RING_AGAIN,
          "producer is full before consumer close");
    check(ipc_ring_destroy(&ccs, ccap) == IPC_RING_OK,
          "destroy consumer endpoint with full ring");
    check(ipc_ring_wait_probe(&pcs, pcap) == IPC_RING_ECLOSED,
          "producer wait probe reports ECLOSED after consumer close");
    ipc_ring_info_t info;
    check(ipc_ring_info(&pcs, pcap, &info) == IPC_RING_OK &&
          (info.flags & IPC_RING_INFO_PEER_CLOSED),
          "producer info reports peer closed");
    check(ipc_ring_destroy(&pcs, pcap) == IPC_RING_OK,
          "destroy producer endpoint after peer close");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "ring freed after peer-closed producer destroy");
    ipc_ring_test_reset();
    cspace_destroy(&pcs);
    cspace_destroy(&ccs);
}

// ---------------------------------------------------------------------------
// Single-cap revoke/delete purge hooks and whole-CSpace teardown
// ---------------------------------------------------------------------------
static void test_purge_and_teardown(void) {
    cspace_t pcs, ccs;
    cspace_init(&pcs);
    cspace_init(&ccs);
    ipc_ring_test_reset();

    // Simulate SYS_CAP_REVOKE: capture object/rights, revoke slot, purge.
    uint32_t pcap = 0, ccap = 0;
    check(ipc_ring_create(&pcs, &ccs, 2, 1024, &pcap, &ccap) == IPC_RING_OK,
          "create ring for cap-revoke purge test");
    uint64_t out_va = 0;
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "map producer for cap-revoke purge test");
    check(ipc_ring_map(&ccs, ccap, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "map consumer for cap-revoke purge test");
    cap_t c;
    check(cap_lookup(&pcs, pcap, &c) == 0, "capture producer cap");
    int role = ipc_ring_role_from_rights(c.rights);
    uint64_t id = c.object_ptr;
    check(role == (int)IPC_RING_ROLE_PRODUCER,
          "producer cap rights decode to producer role");
    check(cap_revoke(&pcs, pcap, CAP_RIGHT_REVOKE) == 0,
          "revoke producer capability slot");
    check(ipc_ring_purge_slot(&pcs, id, (uint32_t)role) == 1,
          "purge_slot closes and unmaps producer endpoint");
    check(ipc_ring_purge_slot(&pcs, id, (uint32_t)role) == 0,
          "second purge_slot is a no-op");
    check(ipc_ring_purge_slot(&ccs, id, 99) == 0,
          "purge_slot rejects invalid role");
    check(ipc_ring_test_map_ptr(PROD_VA) == NULL &&
          ipc_ring_test_map_ptr(CONS_VA) != NULL &&
          ipc_ring_test_mapped_regions() == 1,
          "revoke purge unmaps only the revoked endpoint window");
    ipc_ring_info_t info;
    check(ipc_ring_info(&ccs, ccap, &info) == IPC_RING_OK &&
          (info.flags & IPC_RING_INFO_PEER_CLOSED),
          "peer sees closed after cap-revoke purge");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_ECLOSED,
          "peer wait probe reports ECLOSED after cap-revoke purge");

    // Simulate SYS_CAP_DELETE on the consumer endpoint.
    check(cap_lookup(&ccs, ccap, &c) == 0, "capture consumer cap");
    role = ipc_ring_role_from_rights(c.rights);
    id = c.object_ptr;
    check(role == (int)IPC_RING_ROLE_CONSUMER,
          "consumer cap rights decode to consumer role");
    check(cap_delete(&ccs, ccap, CAP_RIGHT_REVOKE) == 0,
          "delete consumer capability slot");
    check(ipc_ring_purge_slot(&ccs, id, (uint32_t)role) == 1,
          "purge_slot closes consumer endpoint");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "ring pages freed after both purge hooks");

    // Whole-CSpace purge closes all endpoints owned by that CSpace, leaves
    // the peer endpoint alive, and wakes EOF; second purge is a no-op.
    check(ipc_ring_create(&pcs, &ccs, 2, 1024, &pcap, &ccap) == IPC_RING_OK,
          "create ring for CSpace purge test");
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK &&
          ipc_ring_map(&ccs, ccap, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "map both endpoints for CSpace purge test");
    check(ipc_ring_purge_cspace(NULL) == 0,
          "purge_cspace rejects NULL CSpace");
    check(ipc_ring_purge_cspace(&pcs) == 1,
          "purge_cspace closes producer endpoint");
    check(ipc_ring_purge_cspace(&pcs) == 0,
          "second purge_cspace is a no-op");
    check(ipc_ring_test_map_ptr(PROD_VA) == NULL &&
          ipc_ring_test_map_ptr(CONS_VA) != NULL &&
          ipc_ring_test_mapped_regions() == 1,
          "purge_cspace unmaps only purged CSpace window");
    check(ipc_ring_wait_probe(&ccs, ccap) == IPC_RING_ECLOSED,
          "peer endpoint sees EOF after CSpace purge");
    check(ipc_ring_purge_cspace(&ccs) == 1,
          "purge_cspace closes remaining consumer endpoint");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "ring pages freed after both CSpaces purged");

    ipc_ring_test_reset();
    cspace_destroy(&pcs);
    cspace_destroy(&ccs);
}

// ---------------------------------------------------------------------------
// Same-CSpace ring (user syscall shape) and map failure rollback
// ---------------------------------------------------------------------------
static void test_same_cspace_and_map_rollback(void) {
    cspace_t cs;
    cspace_init(&cs);
    ipc_ring_test_reset();

    uint32_t caps[2] = {0, 0};
    check(ipc_ring_create(&cs, &cs, 2, 512, caps, &caps[1]) ==
          IPC_RING_OK, "create same-CSpace ring (user syscall shape)");
    uint32_t pcap = caps[0], ccap = caps[1];
    uint64_t out_va = 0;
    check(ipc_ring_map(&cs, pcap, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK &&
          ipc_ring_map(&cs, ccap, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "same CSpace maps both endpoints at distinct VAs");
    void *pp = ipc_ring_test_map_ptr(PROD_VA);
    void *cp = ipc_ring_test_map_ptr(CONS_VA);
    ipc_ring_ticket_t t;
    uint8_t *slot = NULL;
    check(ipc_ring_producer_begin(pp, &t, &slot) == 1,
          "same-CSpace producer reserves slot");
    slot[0] = 0x42;
    check(ipc_ring_producer_publish(pp, &t, 1) == 1,
          "same-CSpace producer publishes");
    uint32_t len = 0;
    const uint8_t *payload = NULL;
    uint64_t tail = 0;
    check(ipc_ring_consumer_begin(cp, &len, &payload, &tail) == 1 &&
          len == 1 && payload[0] == 0x42,
          "same-CSpace consumer reads shared slot");
    ipc_ring_consumer_commit(cp, tail);
    check(ipc_ring_unmap(&cs, PROD_VA) == IPC_RING_OK &&
          ipc_ring_unmap(&cs, CONS_VA) == IPC_RING_OK,
          "same CSpace unmaps both windows");
    check(ipc_ring_test_mapped_regions() == 0,
          "both same-CSpace windows removed");
    check(ipc_ring_destroy(&cs, pcap) == IPC_RING_OK &&
          ipc_ring_destroy(&cs, ccap) == IPC_RING_OK,
          "same-CSpace destroy closes both ends");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0,
          "same-CSpace ring pages freed");

    // Map-failure rollback: two rings mapped at the same host VA (simulating a
    // page-table collision in the kernel) → second map fails EBUSY, clears its
    // mapping state, and a retry at a free VA succeeds.
    uint32_t p1 = 0, c1 = 0, p2 = 0, c2 = 0;
    check(ipc_ring_create(&cs, &cs, 2, 512, &p1, &c1) == IPC_RING_OK &&
          ipc_ring_create(&cs, &cs, 2, 512, &p2, &c2) == IPC_RING_OK,
          "create two rings for map-failure rollback test");
    check(ipc_ring_map(&cs, p1, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "map ring 1 producer at VA");
    check(ipc_ring_map(&cs, p2, PROD_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_EBUSY,
          "colliding map fails EBUSY and rolls back");
    check(ipc_ring_test_mapped_regions() == 1,
          "failed map leaves no window installed");
    check(ipc_ring_map(&cs, p2, CONS_VA, TEST_AS, TEST_ASID,
                       &out_va) == IPC_RING_OK,
          "failed endpoint can be mapped again at a free VA");
    check(ipc_ring_test_mapped_regions() == 2,
          "retried map installs window");
    ipc_ring_destroy(&cs, p1);
    ipc_ring_destroy(&cs, c1);
    ipc_ring_destroy(&cs, p2);
    ipc_ring_destroy(&cs, c2);
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "rollback test rings fully freed");

    ipc_ring_test_reset();
    cspace_destroy(&cs);
}

// ---------------------------------------------------------------------------
// Concurrent stress: create/map/notify/destroy across threads
// ---------------------------------------------------------------------------
typedef struct {
    int id;
    int iters;
    int errors;
} ring_stress_args_t;

static void *ring_stress_thread(void *arg) {
    ring_stress_args_t *a = (ring_stress_args_t *)arg;
    cspace_t cs;
    cspace_init(&cs);
    uint64_t base = 0x0000000048000000ULL +
                    (uint64_t)a->id * 0x2000000ULL;
    uint64_t pva = base;
    uint64_t cva = base + 0x1000000ULL;
    for (int i = 0; i < a->iters; i++) {
        uint32_t p = 0, c = 0;
        if (ipc_ring_create(&cs, &cs, 2, 1024, &p, &c) != IPC_RING_OK) {
            a->errors++;
            continue;
        }
        uint64_t out = 0;
        int mapped = 0;
        if (ipc_ring_map(&cs, p, pva, TEST_AS, TEST_ASID, &out) !=
                IPC_RING_OK ||
            ipc_ring_map(&cs, c, cva, TEST_AS, TEST_ASID, &out) !=
                IPC_RING_OK) {
            a->errors++;
        } else {
            mapped = 1;
            if (ipc_ring_notify(&cs, p) != IPC_RING_OK) a->errors++;
            if (ipc_ring_wait_probe(&cs, p) != IPC_RING_READY) a->errors++;
            if (ipc_ring_wait_probe(&cs, c) != IPC_RING_AGAIN) a->errors++;
            void *pp = ipc_ring_test_map_ptr(pva);
            void *cp = ipc_ring_test_map_ptr(cva);
            if (!pp || !cp || pp != cp) {
                a->errors++;
            } else {
                ipc_ring_ticket_t t;
                uint8_t *slot = NULL;
                if (!ipc_ring_producer_begin(pp, &t, &slot)) {
                    a->errors++;
                } else {
                    slot[0] = (uint8_t)(a->id + 1);
                    if (!ipc_ring_producer_publish(pp, &t, 1)) {
                        a->errors++;
                    } else {
                        uint32_t len = 0;
                        const uint8_t *pl = NULL;
                        uint64_t tail = 0;
                        if (!ipc_ring_consumer_begin(cp, &len, &pl, &tail) ||
                            len != 1 || pl[0] != (uint8_t)(a->id + 1)) {
                            a->errors++;
                        } else {
                            ipc_ring_consumer_commit(cp, tail);
                        }
                    }
                }
            }
        }
        if (mapped) {
            if (ipc_ring_unmap(&cs, pva) != IPC_RING_OK) a->errors++;
            if (ipc_ring_unmap(&cs, cva) != IPC_RING_OK) a->errors++;
        }
        if (ipc_ring_destroy(&cs, p) != IPC_RING_OK) a->errors++;
        if (ipc_ring_destroy(&cs, c) != IPC_RING_OK) a->errors++;
    }
    cspace_destroy(&cs);
    return NULL;
}

static void test_concurrent_stress(void) {
    enum { THREADS = 4, ITERS = 150 };
    pthread_t th[THREADS];
    ring_stress_args_t args[THREADS];
    int spawned = 1;
    for (int i = 0; i < THREADS; i++) {
        args[i].id = i;
        args[i].iters = ITERS;
        args[i].errors = 0;
        if (pthread_create(&th[i], NULL, ring_stress_thread, &args[i]) != 0)
            spawned = 0;
    }
    check(spawned, "spawn 4 concurrent ring stress threads");
    int total_errors = 0;
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
        total_errors += args[i].errors;
    }
    check(total_errors == 0,
          "concurrent create/map/notify/destroy stress (4x150) is clean");
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_alloc_pages() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "concurrent stress leaves no rings, pages or mappings");
    ipc_ring_test_reset();
}

// ---------------------------------------------------------------------------
// Real two-thread SPSC zero-copy streaming stress
// ---------------------------------------------------------------------------
typedef struct {
    void *prod_map;
    void *cons_map;
    uint32_t count;
    int errors;
} spsc_args_t;

static void *spsc_producer_thread(void *arg) {
    spsc_args_t *a = (spsc_args_t *)arg;
    ipc_ring_hdr_t *h = ipc_ring_header(a->prod_map);
    for (uint32_t i = 0; i < a->count; i++) {
        ipc_ring_ticket_t t;
        uint8_t *slot = NULL;
        while (!ipc_ring_producer_begin(a->prod_map, &t, &slot))
            sched_yield();
        uint32_t seq = i + 1;
        for (int b = 0; b < 4; b++)
            slot[b] = (uint8_t)(seq >> (b * 8));
        for (int b = 4; b < 64; b++)
            slot[b] = (uint8_t)(seq + (uint32_t)b);
        if (!ipc_ring_producer_publish(a->prod_map, &t, 64)) {
            a->errors++;
            return NULL;
        }
        (void)h;
    }
    return NULL;
}

static void *spsc_consumer_thread(void *arg) {
    spsc_args_t *a = (spsc_args_t *)arg;
    uint32_t received = 0;
    while (received < a->count) {
        ipc_ring_ticket_t dummy;
        uint8_t *dp = NULL;
        (void)dummy; (void)dp;
        // Reuse wait_probe via raw header readiness check: the kernel gate
        // part is exercised separately; here we stream through the protocol.
        ipc_ring_hdr_t *h = ipc_ring_header(a->cons_map);
        uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
        uint64_t head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
        if (head == tail) {
            sched_yield();
            continue;
        }
        uint32_t len = 0;
        const uint8_t *payload = NULL;
        uint64_t out_tail = 0;
        if (!ipc_ring_consumer_begin(a->cons_map, &len, &payload,
                                     &out_tail) ||
            len != 64 || out_tail != tail) {
            a->errors++;
            return NULL;
        }
        uint32_t seq = received + 1;
        for (int b = 0; b < 4; b++) {
            if (payload[b] != (uint8_t)(seq >> (b * 8))) {
                a->errors++;
                return NULL;
            }
        }
        for (int b = 4; b < 64; b++) {
            if (payload[b] != (uint8_t)(seq + (uint32_t)b)) {
                a->errors++;
                return NULL;
            }
        }
        ipc_ring_consumer_commit(a->cons_map, out_tail);
        received++;
    }
    return NULL;
}

static void test_spsc_threads(void) {
    cspace_t pcs, ccs;
    cspace_init(&pcs);
    cspace_init(&ccs);
    ipc_ring_test_reset();
    uint32_t pcap = 0, ccap = 0;
    check(ipc_ring_create(&pcs, &ccs, 16, 128, &pcap, &ccap) == IPC_RING_OK,
          "create ring for two-thread SPSC stress");
    uint64_t out = 0;
    check(ipc_ring_map(&pcs, pcap, PROD_VA, TEST_AS, TEST_ASID, &out) ==
          IPC_RING_OK &&
          ipc_ring_map(&ccs, ccap, CONS_VA, TEST_AS, TEST_ASID, &out) ==
          IPC_RING_OK,
          "map both endpoints for SPSC stress");
    spsc_args_t pa = {
        ipc_ring_test_map_ptr(PROD_VA),
        ipc_ring_test_map_ptr(CONS_VA),
        5000, 0
    };
    pthread_t pt, ct;
    check(pthread_create(&pt, NULL, spsc_producer_thread, &pa) == 0,
          "spawn SPSC producer thread");
    check(pthread_create(&ct, NULL, spsc_consumer_thread, &pa) == 0,
          "spawn SPSC consumer thread");
    pthread_join(pt, NULL);
    pthread_join(ct, NULL);
    check(pa.errors == 0,
          "two-thread SPSC zero-copy stream (5000 messages) verified");
    ipc_ring_destroy(&pcs, pcap);
    ipc_ring_destroy(&ccs, ccap);
    check(ipc_ring_test_active() == 0 &&
          ipc_ring_test_alloc_regions() == 0 &&
          ipc_ring_test_mapped_regions() == 0,
          "SPSC stress ring fully freed");
    ipc_ring_test_reset();
    cspace_destroy(&pcs);
    cspace_destroy(&ccs);
}

int main(void) {
    ipc_ring_init();
    test_create_and_validation();
    test_ring_table_exhaustion();
    test_cross_cspace_map_and_protocol();
    test_producer_eof_and_full_close();
    test_purge_and_teardown();
    test_same_cspace_and_map_rollback();
    test_spsc_threads();
    test_concurrent_stress();

    if (g_failures == 0) {
        printf("IPC_RING_TEST_OK\n");
        return 0;
    }
    printf("IPC_RING_TEST_FAIL (%d)\n", g_failures);
    return 1;
}

#else  // !STANDALONE -> libFuzzer

#include <assert.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;
    cspace_t a, b;
    cspace_init(&a);
    cspace_init(&b);
    ipc_ring_test_reset();

    size_t pos = 0;
    for (int op = 0; op < 12 && pos < size; op++) {
        uint8_t cmd = data[pos++];
        uint8_t sel = data[pos % size];
        pos++;
        switch (cmd % 9) {
        case 0: {   // create (same or cross CSpace, valid or invalid size)
            uint32_t entries = (sel & 0x40) ? 0u : (1u + (uint32_t)(sel & 0xF));
            uint32_t slot = (sel & 0x80) ? (1u + (uint32_t)(sel & 0x3F) * 97u)
                                         : 4096u;
            cspace_t *pcs = (sel & 1) ? &a : &b;
            cspace_t *ccs = (sel & 2) ? &a : &b;
            uint32_t p = 0, c = 0;
            ipc_ring_create(pcs, ccs, entries, slot, &p, &c);
            break;
        }
        case 1: {   // map a random cap slot at one of the fixed VAs
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            uint64_t va = (sel & 2) ? PROD_VA : CONS_VA;
            uint64_t out = 0;
            ipc_ring_map(cs, cap, va, TEST_AS, TEST_ASID, &out);
            break;
        }
        case 2: {   // unmap
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint64_t va = (sel & 2) ? PROD_VA : CONS_VA;
            ipc_ring_unmap(cs, va);
            break;
        }
        case 3: {   // info
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            ipc_ring_info_t info;
            ipc_ring_info(cs, cap, &info);
            break;
        }
        case 4: {   // notify
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            ipc_ring_notify(cs, cap);
            break;
        }
        case 5: {   // wait probe
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            ipc_ring_wait_probe(cs, cap);
            break;
        }
        case 6: {   // destroy
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            ipc_ring_destroy(cs, cap);
            break;
        }
        case 7: {   // cap revoke/delete + purge-slot (syscall teardown path)
            cspace_t *cs = (sel & 1) ? &a : &b;
            uint32_t cap = (uint32_t)(data[pos % size] % CSPACE_SIZE);
            cap_t c;
            if (cap_lookup(cs, cap, &c) == 0 &&
                c.type == CAP_TYPE_IPC_RING) {
                int role = ipc_ring_role_from_rights(c.rights);
                int rc = (sel & 2) ? cap_revoke(cs, cap, CAP_RIGHT_REVOKE)
                                   : cap_delete(cs, cap, CAP_RIGHT_REVOKE);
                if (rc == 0 && role >= 0)
                    ipc_ring_purge_slot(cs, c.object_ptr, (uint32_t)role);
            }
            break;
        }
        case 8: {   // whole-CSpace teardown
            cspace_t *cs = (sel & 1) ? &a : &b;
            if (sel & 2) cap_revoke_all(cs);
            ipc_ring_purge_cspace(cs);
            break;
        }
        }
        int active = ipc_ring_test_active();
        assert(ipc_ring_test_alloc_regions() == active);
        assert(ipc_ring_test_mapped_regions() <= 2 * active);
        if (active == 0) {
            assert(ipc_ring_test_mapped_regions() == 0);
            assert(ipc_ring_test_alloc_pages() == 0);
        } else {
            assert(ipc_ring_test_alloc_pages() > 0);
        }
    }

    cap_revoke_all(&a);
    cap_revoke_all(&b);
    ipc_ring_purge_cspace(&a);
    ipc_ring_purge_cspace(&b);
    assert(ipc_ring_test_active() == 0);
    assert(ipc_ring_test_alloc_regions() == 0);
    assert(ipc_ring_test_alloc_pages() == 0);
    assert(ipc_ring_test_mapped_regions() == 0);
    cspace_destroy(&a);
    cspace_destroy(&b);
    ipc_ring_test_reset();
    return 0;
}

#endif // STANDALONE
