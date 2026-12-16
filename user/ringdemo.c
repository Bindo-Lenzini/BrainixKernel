// user/ringdemo.c
//
// End-to-end zero-copy IPC ring demo (Roadmap 2.0 item 1). Creates an SPSC
// ring channel, maps the producer and consumer endpoints into this process at
// two distinct VAs, exchanges payloads directly through the shared memory with
// the lock-free protocol from include/ipc_ring_proto.h (no kernel copy on the
// data path), exercises the doorbell/wait path, verifies EOF after the producer
// end is destroyed, and tears the ring down.
//
// Not part of the smoke/security path; run explicitly from the shell.

#include "libc.h"
#include "user.h"
#include "vfs.h"

#define RING_ENTRIES 4u
#define RING_SLOT    1024u
#define PROD_VA      ((void *)0x0000000042000000ULL)
#define CONS_VA      ((void *)0x0000000043000000ULL)

static unsigned char pattern(unsigned int msg, unsigned int off) {
    return (unsigned char)(msg * 31u + off * 7u + 1u);
}

int main(void) {
    unsigned int caps[2] = {0, 0};
    if (ipc_ring_create(RING_ENTRIES, RING_SLOT, caps) != 0) {
        puts("[ringdemo] create failed");
        return 1;
    }
    unsigned int pcap = caps[0];
    unsigned int ccap = caps[1];

    if (ipc_ring_map(pcap, PROD_VA) != 0) {
        puts("[ringdemo] producer map failed");
        ipc_ring_destroy(pcap);
        ipc_ring_destroy(ccap);
        return 1;
    }
    if (ipc_ring_map(ccap, CONS_VA) != 0) {
        puts("[ringdemo] consumer map failed");
        ipc_ring_unmap(PROD_VA);
        ipc_ring_destroy(pcap);
        ipc_ring_destroy(ccap);
        return 1;
    }

    int ok = 1;
    ipc_ring_info_t pinfo, cinfo;
    if (ipc_ring_info(pcap, &pinfo) != 0 ||
        ipc_ring_info(ccap, &cinfo) != 0 ||
        pinfo.role != IPC_RING_ROLE_PRODUCER ||
        cinfo.role != IPC_RING_ROLE_CONSUMER ||
        pinfo.entries != RING_ENTRIES ||
        pinfo.slot_size != RING_SLOT ||
        pinfo.total_len != cinfo.total_len) {
        puts("[ringdemo] info mismatch");
        ok = 0;
    }

    // Producer fills three of the four slots directly in shared memory.
    for (unsigned int m = 0; m < 3 && ok; m++) {
        ipc_ring_ticket_t t;
        uint8_t *slot = 0;
        if (!ipc_ring_producer_begin(PROD_VA, &t, &slot)) {
            puts("[ringdemo] producer begin failed");
            ok = 0;
            break;
        }
        for (unsigned int i = 0; i < RING_SLOT; i++) slot[i] = pattern(m, i);
        if (!ipc_ring_producer_publish(PROD_VA, &t, RING_SLOT)) {
            puts("[ringdemo] producer publish failed");
            ok = 0;
            break;
        }
    }

    // Consumer reads the same bytes through its own mapping and commits them.
    for (unsigned int m = 0; m < 3 && ok; m++) {
        uint32_t len = 0;
        const uint8_t *payload = 0;
        uint64_t tail = 0;
        if (!ipc_ring_consumer_begin(CONS_VA, &len, &payload, &tail) ||
            len != RING_SLOT) {
            puts("[ringdemo] consumer begin failed");
            ok = 0;
            break;
        }
        for (unsigned int i = 0; i < RING_SLOT; i++) {
            if (payload[i] != pattern(m, i)) {
                puts("[ringdemo] payload mismatch (not zero-copy shared memory)");
                ok = 0;
                break;
            }
        }
        ipc_ring_consumer_commit(CONS_VA, tail);
    }

    // Doorbell: after draining, the producer has free slots and its wait
    // probe succeeds immediately; a fresh message + notify makes the consumer
    // wait probe report READY.
    if (ok) {
        if (ipc_ring_wait(pcap) != IPC_RING_WAIT_READY) {
            puts("[ringdemo] producer wait probe failed");
            ok = 0;
        }
        ipc_ring_ticket_t t;
        uint8_t *slot = 0;
        if (ok &&
            (!ipc_ring_producer_begin(PROD_VA, &t, &slot) ||
             !ipc_ring_producer_publish(PROD_VA, &t, 8) ||
             ipc_ring_notify(pcap) != 0 ||
             ipc_ring_wait(ccap) != IPC_RING_WAIT_READY)) {
            puts("[ringdemo] doorbell wait failed");
            ok = 0;
        }
        uint32_t len = 0;
        const uint8_t *payload = 0;
        uint64_t tail = 0;
        if (ok && (!ipc_ring_consumer_begin(CONS_VA, &len, &payload, &tail) ||
                   len != 8)) {
            puts("[ringdemo] consumer drain failed");
            ok = 0;
        }
        if (ok) ipc_ring_consumer_commit(CONS_VA, tail);
    }

    // Close the producer end; the consumer observes EOF after draining.
    if (ipc_ring_unmap(PROD_VA) != 0) {
        puts("[ringdemo] producer unmap failed");
        ok = 0;
    }
    if (ipc_ring_destroy(pcap) != 0) {
        puts("[ringdemo] producer destroy failed");
        ok = 0;
    }
    if (ok) {
        if (ipc_ring_wait(ccap) != IPC_RING_WAIT_CLOSED) {
            puts("[ringdemo] consumer did not observe EOF");
            ok = 0;
        }
        ipc_ring_info_t after;
        if (ipc_ring_info(ccap, &after) != 0 ||
            !(after.flags & IPC_RING_INFO_PEER_CLOSED)) {
            puts("[ringdemo] peer-closed flag missing");
            ok = 0;
        }
    }
    if (ipc_ring_unmap(CONS_VA) != 0) {
        puts("[ringdemo] consumer unmap failed");
        ok = 0;
    }
    if (ipc_ring_destroy(ccap) != 0) {
        puts("[ringdemo] consumer destroy failed");
        ok = 0;
    }

    if (ok) {
        puts("[ringdemo] zero-copy IPC ring round-trip passed");
        return 0;
    }
    puts("[ringdemo] zero-copy IPC ring round-trip FAILED");
    return 1;
}
