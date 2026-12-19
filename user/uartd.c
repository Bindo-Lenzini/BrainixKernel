// user/uartd.c
//
// EL0 driver pilot (Stage 4: user-space drivers). A supervised user-space
// driver that owns the PL011 UART through a bounded CAP_TYPE_MMIO capability:
// it maps the device MMIO window into its own address space (SYS_DEV_MAP,
// capability-gated), registers as the UART IRQ handler (SYS_DEV_IRQ_REGISTER,
// gated on the same capability), and observes device interrupts through the
// mapped window (SYS_DEV_IRQ_COUNT). It is registered as a managed service, so
// a crash is isolated (the kernel survives a user fault) and the Reincarnation
// Supervisor restarts it with exactly the same bounded authority.
//
// First instance (service_gen == 1): report RUNNING, then deliberately fault on
// the first UART interrupt to prove that a faulting EL0 driver neither takes
// the kernel down nor leaks a dangling handler. The supervisor restarts it.
//
// Restarted instance (service_gen >= 2): report RESTARTED and run normally,
// reading the UART status registers through the capability-gated MMIO window
// as the device interrupts arrive.

#include "libc.h"
#include "user.h"

static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}


#define CAP_TYPE_MMIO      7
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

// A free user VA for the device window (below the 2 GiB stack top, clear of
// code/data/heap for a small driver).
#define UART_VA      ((void *)0x0000000060000000ULL)
#define UART_WINDOW  0x1000
#define UART_FR_OFF  0x18
#define UART_MIS_OFF 0x40

// Log a fixed string directly to the UART through SYS_DEV_LOG (gated on the
// UART MMIO capability). The driver logs this way rather than via the user
// console service so a marker is never dropped by a full console-out queue
// while an unrelated task floods the console (e.g. the smoke `test`/`smpstress`).
static void dlog(const char *s) {
    unsigned long n = 0;
    while (s[n] && n < 256) n++;
    dev_log(s, n);
}

// Log a line: prefix + decimal value + " fr=0x" + hex value.
static void dlog_irq(const char *prefix, unsigned long long val,
                     unsigned int fr) {
    char buf[96];
    int n = 0;
    for (int i = 0; prefix[i] && i < 40; i++) buf[n++] = prefix[i];
    char tmp[24];
    int t = 0;
    unsigned long long v = val;
    if (v == 0) tmp[t++] = '0';
    while (v && t < 20) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
    while (t > 0) buf[n++] = tmp[--t];
    buf[n++] = ' '; buf[n++] = 'f'; buf[n++] = 'r'; buf[n++] = '='; buf[n++] = '0'; buf[n++] = 'x';
    t = 0;
    v = fr;
    if (v == 0) tmp[t++] = '0';
    while (v && t < 16) {
        unsigned d = (unsigned)(v & 0xF);
        tmp[t++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    while (t > 0) buf[n++] = tmp[--t];
    buf[n++] = '\n';
    dev_log(buf, (unsigned long)n);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t gen = service_gen();   // 0 = unmanaged, 1 = first start, >=2 = restart

    int cap = (int)cap_find(CAP_TYPE_MMIO);
    if (cap < 0) {
        dlog("[uartd] no CAP_TYPE_MMIO capability\n");
        exit(1);
    }

    if (dev_map((unsigned)cap, UART_VA, 0, UART_WINDOW,
                CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[uartd] dev_map (MMIO capability gate) failed\n");
        exit(1);
    }
    if (dev_irq_register((unsigned)cap) != 0) {
        dlog("[uartd] dev_irq_register failed\n");
        exit(1);
    }

    volatile uint32_t *fr  = (volatile uint32_t *)((char *)UART_VA + UART_FR_OFF);
    volatile uint32_t *mis = (volatile uint32_t *)((char *)UART_VA + UART_MIS_OFF);

    if (gen <= 1) {
        // First instance: prove isolation by faulting once on the first UART
        // interrupt. The kernel must survive and the supervisor must restart.
        dlog("BRAINIX_DEVDRIVER_RUNNING\n");
        for (;;) {
            if (dev_irq_count() > 0) {
                dlog("BRAINIX_DEVDRIVER_CRASHED\n");
                volatile int *bad = (int *)0x1000;   // unmapped user address
                *bad = 1;                            // -> EL0 data abort
                dlog("[uartd] fault did not fault?!\n");
                exit(2);
            }
            sleep_ms(1);
        }
    }

    // Restarted instance: run normally, observing the device through the
    // capability-gated mapping.
    dlog("BRAINIX_DEVDRIVER_RESTARTED\n");
    uint64_t last = (uint64_t)dev_irq_count();
    for (;;) {
        uint64_t n = (uint64_t)dev_irq_count();
        if (n != last) {
            uint32_t frv = *fr;   // touch the device through the mapping
            (void)*mis;
            last = n;
            dlog_irq("[uartd] uart irq count=", n, frv);
        }
        sleep_ms(1);
    }
    return 0;
}
