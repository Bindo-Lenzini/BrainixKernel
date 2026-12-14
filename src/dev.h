// BrainixKernel — dev.h
//
// Kernel-side hooks for the EL0 driver framework. A user-space driver task
// registers itself (through SYS_DEV_IRQ_REGISTER, gated on a live bounded
// CAP_TYPE_MMIO capability for the device) as the handler for a device IRQ;
// the kernel then delivers the IRQ to the task by bumping its per-task
// dev_irq_count, which the task polls with SYS_DEV_IRQ_COUNT. Registration is
// cleared on task teardown so a dying driver never leaves a dangling handler.
//
// The UART pilot routes the PL011 IRQ (IRQ 33) to the registered driver in
// addition to the kernel's own RX drain, which keeps the console service
// working while the driver observes the interrupts it is authorized for.

#ifndef BRAINIX_DEV_H
#define BRAINIX_DEV_H

struct task;

// Register `t` as the handler for the UART device IRQ. Clears its counter.
void dev_irq_register_uart(struct task *t);

// Clear the UART IRQ handler if it is `t` (called on task teardown).
void dev_irq_unregister_uart(struct task *t);

// Called from the UART IRQ path: bump the registered driver's IRQ counter.
void dev_irq_note_uart(void);

#endif // BRAINIX_DEV_H
