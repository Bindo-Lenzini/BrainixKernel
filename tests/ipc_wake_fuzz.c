// tests/ipc_wake_fuzz.c
//
// Host harness for the IPC wake chain under SMP: src/ipc.c + src/sched.c.
//
//   - STANDALONE: a deterministic regression proving a receiver blocked on an
//     empty console-style channel is woken by a peer send and re-reads the
//     message (no lost wakeup through the real sched block/wake generation),
//     plus a concurrent producer/consumer stress over the IPC queue.
//
//   - default (libFuzzer): a single-threaded state-machine fuzz target that
//     drives ipc_send/peek/consume/send_endpoint/send_vfs/send_initrd/
//     send_bkfs/close/ref with random payloads, lengths, capacities and
//     transfer types, then verifies no backing page leaked. Built with
//     -fsanitize=fuzzer,address,undefined to catch OOB/UB/leaks.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "ipc.h"
#include "sched.h"
#include "cpu.h"
#include "physmem.h"

extern void sched_test_set_cpu_id(uint32_t cpu_id);
extern void sched_test_reset(void);

// ------------------------------------------------------------- stubs ----
#define TEST_PAGE_LIMIT 64
typedef struct { void *address; uint16_t refs; } test_page_t;
static test_page_t pages[TEST_PAGE_LIMIT];
static uint32_t bkfs_refs[256];

int bkfs_inode_retain(int inode) {
    if (inode < 0 || inode >= 256 || bkfs_refs[inode] == UINT32_MAX) return -1;
    bkfs_refs[inode]++;
    return 0;
}
void bkfs_inode_release(int inode) {
    if (inode >= 0 && inode < 256 && bkfs_refs[inode] > 0) bkfs_refs[inode]--;
}
void *phys_alloc_page(void) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address) continue;
        void *page = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
        if (!page) return NULL;
        pages[i].address = page;
        pages[i].refs = 1;
        return page;
    }
    return NULL;
}
void phys_free_page(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address != address) continue;
        if (--pages[i].refs == 0) {
            free(pages[i].address);
            pages[i].address = NULL;
        }
        return;
    }
}
void phys_inc_ref(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++)
        if (pages[i].address == address && pages[i].refs != UINT16_MAX) {
            pages[i].refs++;
            return;
        }
}
uint16_t phys_get_ref(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++)
        if (pages[i].address == address) return pages[i].refs;
    return 0;
}
static int active_pages(void) {
    int count = 0;
    for (int i = 0; i < TEST_PAGE_LIMIT; i++)
        if (pages[i].address) count++;
    return count;
}

void mmu_switch_ttbr0(uint64_t l0_pa, uint16_t asid) { (void)l0_pa; (void)asid; }
uint64_t mmu_get_empty_l0_pa(void) { return 0; }
void jump_to_frame(uint64_t sp) { (void)sp; abort(); }

static task_t *g_destroyed[64];
static unsigned g_destroyed_count;
void task_destroy(task_t *task) {
    if (g_destroyed_count < sizeof(g_destroyed) / sizeof(g_destroyed[0]))
        g_destroyed[g_destroyed_count++] = task;
}

// ------------------------------------------------------------- checks ----
static int check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); return 0; }
    return 1;
}

#define FRAME_WORDS (0x120 / sizeof(uint64_t))
typedef struct { task_t task; uint64_t frame[FRAME_WORDS]; } slot_t;
static slot_t slot_receiver;
static slot_t slot_peer;
static slot_t slot_idle;

static void slot_init(slot_t *s, uint64_t id, uint32_t state) {
    memset(s, 0, sizeof(*s));
    s->task.id = id;
    s->task.state = state;
    s->task.sp_saved = (uint64_t)(uintptr_t)s->frame;
    s->frame[0x100 / sizeof(uint64_t)] = 0x1004;
}

// Deterministic lost-wakeup regression across the real sched + ipc code.
// Receiver blocks on an empty channel; a peer send + wake must make the
// receiver re-run its peek and observe the message.
static int ipc_lost_wakeup_regression(void) {
    int ok = 1;
    ipc_test_reset();
    sched_test_reset();
    g_destroyed_count = 0;

    int ch = ipc_alloc();
    if (ch < 0) return check(0, "ipc wake: channel alloc");
    ipc_ref(ch, 0);
    ipc_ref(ch, 1);

    slot_init(&slot_receiver, 1, TASK_RUNNING);   // current on CPU 0
    slot_init(&slot_peer, 2, TASK_READY);         // queued peer
    slot_init(&slot_idle, 3, TASK_READY);         // idle, not in queue
    cpu_by_id(0)->idle = &slot_idle.task;
    cpu_by_id(0)->sched_active = 1;
    cpu_by_id(0)->current = &slot_receiver.task;
    sched_add(&slot_receiver.task);
    sched_add(&slot_peer.task);

    // Receiver: snapshot generation, peek empty channel -> block.
    uint64_t frame = (uint64_t)(uintptr_t)slot_receiver.frame;
    slot_receiver.frame[0x100 / sizeof(uint64_t)] = 0x1004;
    uint64_t gen = sched_wait_generation();
    uint8_t probe = 0;
    int peek = ipc_peek(ch, 1, &probe, sizeof(probe));
    ok &= check(peek == IPC_EAGAIN, "ipc wake: empty channel reports EAGAIN");

    // Peek returned EAGAIN, so the receiver blocks; it must switch away.
    uint64_t ret = sched_block_retry_gen(frame, gen);
    ok &= check(ret != frame, "ipc wake: receiver blocks and switches away");
    ok &= check(slot_receiver.task.state == TASK_BLOCKED,
                "ipc wake: receiver is BLOCKED");

    // Peer sends a message and wakes all blocked tasks.
    const uint8_t msg = 0x5A;
    int sent = ipc_send(ch, 0, &msg, sizeof(msg));
    ok &= check(sent == 1, "ipc wake: peer send succeeds");
    sched_wake_blocked();
    ok &= check(slot_receiver.task.state == TASK_READY,
                "ipc wake: send wakes the blocked receiver");

    // Schedule the receiver back: it must re-run the peek and get the message.
    sched_test_set_cpu_id(0);
    (void)sched_yield_from_frame((uint64_t)(uintptr_t)slot_peer.frame);
    ok &= check(slot_receiver.task.state == TASK_RUNNING ||
                slot_receiver.task.state == TASK_READY,
                "ipc wake: receiver becomes runnable after wake");

    uint8_t out = 0;
    int got = ipc_peek(ch, 1, &out, sizeof(out));
    ok &= check(got == 1 && out == msg,
                "ipc wake: receiver observes the peer message after wake");

    ipc_close(ch, 0);
    ipc_close(ch, 1);
    ok &= check(active_pages() == 0,
                "ipc wake: channel teardown releases the backing page");
    printf("PASS: IPC lost-wakeup regression (sched generation + ipc queue)\n");
    return ok;
}

// Console-chain lost-wakeup regression: the shell is woken SPURIOUSLY (a UART
// IRQ wakes every blocked task even though no message was sent to the shell),
// re-runs its peek, sees EAGAIN and blocks again; only then does the peer send.
// This is the wake pattern the console chain exercises and the one a bare
// "block then one wake" test does not cover: the receiver must re-block on a
// fresh generation and still catch the later send.
static int console_spurious_wake_regression(void) {
    int ok = 1;
    ipc_test_reset();
    sched_test_reset();
    g_destroyed_count = 0;

    int ch = ipc_alloc();
    if (ch < 0) return check(0, "console spurious: channel alloc");
    // console-in + console-out on endpoint 0 (both hold refs), shell on 1.
    ipc_ref(ch, 0);
    ipc_ref(ch, 0);
    ipc_ref(ch, 1);

    slot_init(&slot_receiver, 1, TASK_RUNNING);   // shell, current on CPU 0
    slot_init(&slot_peer, 2, TASK_READY);         // console-in, queued
    slot_init(&slot_idle, 3, TASK_READY);         // idle, not in queue
    cpu_by_id(0)->idle = &slot_idle.task;
    cpu_by_id(0)->sched_active = 1;
    cpu_by_id(0)->current = &slot_receiver.task;
    sched_add(&slot_receiver.task);
    sched_add(&slot_peer.task);

    uint64_t frame = (uint64_t)(uintptr_t)slot_receiver.frame;
    uint8_t probe = 0;

    // 1) Shell peeks an empty channel -> EAGAIN, then blocks.
    slot_receiver.frame[0x100 / sizeof(uint64_t)] = 0x1004;
    uint64_t gen = sched_wait_generation();
    ok &= check(ipc_peek(ch, 1, &probe, sizeof(probe)) == IPC_EAGAIN,
                "console spurious: empty channel EAGAIN");
    uint64_t ret = sched_block_retry_gen(frame, gen);
    ok &= check(ret != frame, "console spurious: shell blocks/switches away");
    ok &= check(slot_receiver.task.state == TASK_BLOCKED,
                "console spurious: shell is BLOCKED");

    // 2) UART IRQ wakes every blocked task; no message was sent to the shell.
    sched_wake_blocked();
    ok &= check(slot_receiver.task.state == TASK_READY,
                "console spurious: spurious wake makes shell runnable");

    // 3) Shell is scheduled back, re-runs its peek (EAGAIN again) and blocks
    //    on a fresh generation snapshot.
    sched_test_set_cpu_id(0);
    (void)sched_yield_from_frame((uint64_t)(uintptr_t)slot_peer.frame);
    ok &= check(slot_receiver.task.state == TASK_RUNNING,
                "console spurious: shell resumes after spurious wake");
    ok &= check(ipc_peek(ch, 1, &probe, sizeof(probe)) == IPC_EAGAIN,
                "console spurious: shell re-peeks EAGAIN (no message yet)");
    gen = sched_wait_generation();
    frame = (uint64_t)(uintptr_t)slot_receiver.frame;
    ret = sched_block_retry_gen(frame, gen);
    ok &= check(ret != frame, "console spurious: shell re-blocks");
    ok &= check(slot_receiver.task.state == TASK_BLOCKED,
                "console spurious: shell is BLOCKED again");

    // 4) console-in finally sends; the wake must reach the re-blocked shell.
    const uint8_t msg = 0x5A;
    ok &= check(ipc_send(ch, 0, &msg, sizeof(msg)) == 1,
                "console spurious: peer send succeeds");
    sched_wake_blocked();
    ok &= check(slot_receiver.task.state == TASK_READY,
                "console spurious: send wakes the re-blocked shell");

    // 5) Shell is scheduled back and must observe the message.
    sched_test_set_cpu_id(0);
    (void)sched_yield_from_frame((uint64_t)(uintptr_t)slot_peer.frame);
    uint8_t out = 0;
    ok &= check(ipc_peek(ch, 1, &out, sizeof(out)) == 1 && out == msg,
                "console spurious: shell observes the peer message");

    ipc_close(ch, 0);
    ipc_close(ch, 0);
    ipc_close(ch, 1);
    ok &= check(active_pages() == 0,
                "console spurious: channel teardown releases the page");
    printf("PASS: console spurious-wake regression (re-block on fresh gen)\n");
    return ok;
}

// Concurrent producer/consumer over a live channel with the real IPC queue.
#define STRESS_MESSAGES 4096
static volatile int stress_start;
static volatile int stress_failed;
static int stress_channel;

static void *producer(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&stress_start, __ATOMIC_ACQUIRE)) {}
    for (uint32_t i = 0; i < STRESS_MESSAGES; i++) {
        uint32_t value = i;
        int r;
        do {
            if (__atomic_load_n(&stress_failed, __ATOMIC_RELAXED)) return 0;
            r = ipc_send(stress_channel, 0, &value, sizeof(value));
        } while (r == IPC_EAGAIN);
        if (r != (int)sizeof(value)) {
            __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
            return 0;
        }
        sched_wake_blocked();
    }
    return 0;
}
static void *consumer(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&stress_start, __ATOMIC_ACQUIRE)) {}
    for (uint32_t expected = 0; expected < STRESS_MESSAGES; expected++) {
        uint32_t value;
        ipc_message_info_t info, consumed;
        int r;
        do {
            if (__atomic_load_n(&stress_failed, __ATOMIC_RELAXED)) return 0;
            r = ipc_peek_message(stress_channel, 1, &value, sizeof(value),
                                 &info);
        } while (r == IPC_EAGAIN);
        if (r != (int)sizeof(value) || value != expected ||
            !ipc_consume_message(stress_channel, 1, info.sequence, &consumed)) {
            __atomic_store_n(&stress_failed, 1, __ATOMIC_RELAXED);
            return 0;
        }
        sched_wake_blocked();
    }
    return 0;
}

static int ipc_concurrent_stress(void) {
    int ok = 1;
    ipc_test_reset();
    stress_channel = ipc_alloc();
    if (stress_channel < 0) return check(0, "ipc stress: channel alloc");
    ipc_ref(stress_channel, 0);
    ipc_ref(stress_channel, 1);
    __atomic_store_n(&stress_start, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stress_failed, 0, __ATOMIC_RELAXED);

    pthread_t p, c;
    if (pthread_create(&c, 0, consumer, 0) != 0 ||
        pthread_create(&p, 0, producer, 0) != 0) {
        fprintf(stderr, "FAIL: create ipc stress threads\n");
        return 0;
    }
    __atomic_store_n(&stress_start, 1, __ATOMIC_RELEASE);
    pthread_join(p, 0);
    pthread_join(c, 0);
    ok &= check(!__atomic_load_n(&stress_failed, __ATOMIC_RELAXED),
                "concurrent IPC producer/consumer preserve FIFO order");
    ipc_close(stress_channel, 0);
    ipc_close(stress_channel, 1);
    ok &= check(active_pages() == 0,
                "concurrent IPC teardown releases the channel page");
    printf("PASS: concurrent IPC stress (%u messages)\n", STRESS_MESSAGES);
    return ok;
}

#ifndef STANDALONE
// ---------------------------------------------------------------- fuzz ----
static int fuzz_one_op(uint8_t op, uint8_t arg, int ch) {
    uint8_t payload[64];
    for (int i = 0; i < 64; i++) payload[i] = (uint8_t)(arg + i);
    switch (op % 8) {
        case 0: {  // plain send with random length
            uint32_t len = 1 + (arg % (sizeof(payload) > IPC_MESSAGE_MAX
                                       ? IPC_MESSAGE_MAX
                                       : sizeof(payload)));
            (void)ipc_send(ch, 0, payload, len);
            return 1;
        }
        case 1: {  // peek with random capacity
            uint8_t buf[IPC_MESSAGE_MAX];
            uint32_t cap = 1 + (arg % IPC_MESSAGE_MAX);
            (void)ipc_peek(ch, 1, buf, cap);
            return 1;
        }
        case 2: {  // consume (ticketed) with random sequence; release any
                   // transfer the consumed message pinned, mirroring the
                   // kernel's adopt-or-close ownership rule
            ipc_message_info_t info;
            if (ipc_consume_message(ch, 1, arg, &info)) {
                if (info.transfer_idx >= 0)
                    ipc_close(info.transfer_idx, info.transfer_endpoint);
                else if (info.transfer_type == IPC_TRANSFER_BKFS)
                    bkfs_inode_release(info.transfer_inode);
            }
            return 1;
        }
        case 3: {  // endpoint transfer
            int other = ipc_alloc();
            if (other < 0) return 1;
            ipc_ref(other, 0);
            (void)ipc_send_endpoint(ch, 0, payload, 1 + (arg % 8),
                                    other, 0,
                                    IPC_RIGHT_SEND | IPC_RIGHT_RECEIVE);
            ipc_close(other, 0);
            return 1;
        }
        case 4: {  // VFS transfer
            int other = ipc_alloc();
            if (other < 0) return 1;
            ipc_ref(other, 0);
            (void)ipc_register_vfs_proxy(other, 0, IPC_FILE_RIGHT_READ);
            (void)ipc_send_vfs(ch, 0, payload, 1 + (arg % 8), other, 1,
                               IPC_FILE_RIGHT_READ);
            ipc_close(other, 0);
            return 1;
        }
        case 5: {  // initrd file transfer
            (void)ipc_send_initrd(ch, 0, payload, 1 + (arg % 8), 0x1000 + arg,
                                  arg, IPC_FILE_RIGHT_READ);
            return 1;
        }
        case 6: {  // bkfs inode transfer
            (void)ipc_send_bkfs(ch, 0, payload, 1 + (arg % 8),
                                (int)(arg % 256), arg, IPC_FILE_RIGHT_READ);
            return 1;
        }
        default: {  // close/ref churn on a transient channel (does not disturb
                    // the main channel's balanced refs)
            int tmp = ipc_alloc();
            if (tmp >= 0) {
                ipc_ref(tmp, 0);
                if (arg & 1) ipc_ref(tmp, 0);
                ipc_close(tmp, 0);
                ipc_close(tmp, 0);
            }
            return 1;
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ipc_test_reset();
    int ch = ipc_alloc();
    if (ch < 0) return 0;
    ipc_ref(ch, 0);
    ipc_ref(ch, 1);

    size_t i = 0;
    while (i + 2 <= size) {
        uint8_t op = data[i];
        uint8_t arg = data[i + 1];
        i += 2;
        if (!fuzz_one_op(op, arg, ch)) break;
    }

    ipc_close(ch, 0);
    ipc_close(ch, 1);
    if (active_pages() != 0) {
        fprintf(stderr, "FAIL: fuzz iteration leaked %d page(s)\n",
                active_pages());
        abort();
    }
    return 0;
}
#else
int main(void) {
    int ok = 1;
    ok &= ipc_lost_wakeup_regression();
    ok &= console_spurious_wake_regression();
    ok &= ipc_concurrent_stress();
    printf("%s\n", ok ? "IPC_WAKE_STRESS_OK" : "IPC_WAKE_STRESS_FAIL");
    return ok ? 0 : 1;
}
#endif
