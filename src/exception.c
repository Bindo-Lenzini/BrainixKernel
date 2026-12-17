// BrainixKernel — exception.c
// Обработчик синхронных исключений: SVC, Data/Instruction Abort,
// recovery для uaccess. Диагностика EL0-fault'ов пишется в UART
// и (если задача помечена to_window) в ksh-окно.

#include <stdint.h>
#include "task.h"
#include "sched.h"
#include "syscall.h"
#include "uaccess.h"
#include "mmu.h"
#include "ksh.h"
#include "cpu.h"

extern void uart_puts(const char *s);
extern void uart_puthex(uint64_t v);

// Break a copy-on-write page under the address space's lock, so two threads of
// one mm cannot allocate and install a private copy for the same VA at once.
static int user_cow_fault(task_t *cur, uint64_t far) {
    if (!cur || !cur->mm || !task_ttbr0(cur)) return 0;
    spinlock_irq_state_t irq = spinlock_lock_irqsave(&cur->mm->lock);
    int ok = mmu_cow_fault(task_ttbr0(cur), task_asid(cur), far);
    spinlock_unlock_irqrestore(&cur->mm->lock, irq);
    return ok;
}

// ============================================================
// Форматирование диагностики.
// ============================================================

static int fmt_hex(char *dst, uint64_t v) {
    static const char hx[] = "0123456789ABCDEF";
    dst[0] = '0'; dst[1] = 'x';
    for (int i = 0; i < 16; i++)
        dst[2 + i] = hx[(v >> (60 - i * 4)) & 0xF];
    return 18;
}

static int fmt_str(char *dst, const char *s) {
    int n = 0;
    while (s[n]) { dst[n] = s[n]; n++; }
    return n;
}

// Decode FSC (DFSC/IFSC) в человекочитаемую строку.
static const char *fsc_str(uint32_t fsc) {
    switch (fsc) {
        case 0x01: return "alignment";
        case 0x04: return "translation L0";
        case 0x05: return "translation L1";
        case 0x06: return "translation L2";
        case 0x07: return "translation L3";
        case 0x08: return "access-flag L0";
        case 0x09: return "access-flag L1";
        case 0x0A: return "access-flag L2";
        case 0x0B: return "access-flag L3";
        case 0x0C: return "permission L0";
        case 0x0D: return "permission L1";
        case 0x0E: return "permission L2";
        case 0x0F: return "permission L3";
        case 0x10: return "synchronous-external";
        case 0x11: return "sync-ext tblwalk L0";
        case 0x13: return "sync-ext tblwalk L2";
        case 0x15: return "sync-ext tblwalk L1";
        case 0x17: return "sync-ext tblwalk L3";
        case 0x21: return "alignment (prefetch)";
        default:   return "?";
    }
}

// [fault] task=NAME kind=W/R far=0x... fsc=... elr=0x...
// Пишем в UART; если задача to_window — ещё и в ksh-окно.
static void fault_report(const char *kind, int is_write,
                         uint64_t esr, uint64_t far, uint64_t elr)
{
    char buf[256];
    int n = 0;

    n += fmt_str(buf + n, "\n[fault] ");

    task_t *cur = sched_current();
    if (cur) {
        n += fmt_str(buf + n, "task=");
        n += fmt_str(buf + n, cur->name);
        n += fmt_str(buf + n, " ");
    }

    n += fmt_str(buf + n, kind);
    n += fmt_str(buf + n, is_write ? " W" : " R");

    n += fmt_str(buf + n, " far="); n += fmt_hex(buf + n, far);
    n += fmt_str(buf + n, " fsc=");
    n += fmt_str(buf + n, fsc_str((uint32_t)(esr & 0x3F)));
    n += fmt_str(buf + n, " ec=0x"); n += fmt_hex(buf + n, (esr >> 26) & 0x3F);
    n += fmt_str(buf + n, " elr="); n += fmt_hex(buf + n, elr);
    n += fmt_str(buf + n, "\n");
    buf[n] = 0;

    uart_puts(buf);

    if (cur && cur->to_window) {
        ksh_out_write(buf, (uint32_t)n);
        ksh_out_flush_partial();
    }
}

// ============================================================
// Main handler.
// ============================================================

// An exception taken from EL0 must land on the current task's own kernel
// stack. A mismatch means the scheduler resumed a task with another task's
// frame: report the first occurrence instead of letting it corrupt state.
static void check_exception_stack(uint64_t sp) {
    task_t *cur = sched_current();
    if (!cur || !cur->kstack_base) return;
    uint64_t base = cur->kstack_base;
    if (sp >= base && sp + 0x120 <= base + TASK_STACK_SIZE) return;

    uart_puts("\n[sched bad exception stack] task=");
    uart_puts(cur->name);
    uart_puts(" id="); uart_puthex(cur->id);
    uart_puts(" sp="); uart_puthex(sp);
    uart_puts(" kbase="); uart_puthex(base);
    uart_puts("\n[halted]\n");
    for (;;) __asm__ volatile("wfe");
}

uint64_t exception_sync_handler(uint64_t sp) {
    uint64_t esr, elr, spsr, far = 0;
    __asm__ volatile("mrs %0, esr_el1"  : "=r"(esr));
    __asm__ volatile("mrs %0, elr_el1"  : "=r"(elr));
    __asm__ volatile("mrs %0, spsr_el1" : "=r"(spsr));
    __asm__ volatile("mrs %0, far_el1"  : "=r"(far));

    uint32_t ec = (uint32_t)((esr >> 26) & 0x3F);
    int from_el0 = ((spsr & 0xF) == 0);
    if (from_el0) check_exception_stack(sp);

    // ---------- SVC (syscall) ----------
    if (ec == 0x15) {
        if (from_el0) {
            // in_syscall is per task: a blocking syscall may leave this flag
            // set while the task is switched out, but that no longer affects
            // the task (or idle task) that runs next.
            task_t *cur = sched_current();
            if (cur) cur->in_syscall = 1;
            uint64_t *frame = (uint64_t *)sp;
            // sigreturn must rewrite this exact exception frame, so it cannot
            // go through the generic argument-only dispatcher.
            if (frame[0x40 / 8] == SYS_RT_SIGRETURN) {
                if (cur) cur->in_syscall = 0;
                return signal_rt_sigreturn(sp);
            }
            uint64_t r = syscall_dispatch(sp);
            if (cur && sched_current() == cur) {
                cur->in_syscall = 0;
                // A signal that arrived during a non-blocking syscall is
                // delivered now; the syscall itself already completed.
                __atomic_store_n(&cur->sig.interrupt, 0, __ATOMIC_RELEASE);
                // Deliver any pending signal by rewriting the frame to enter
                // the user handler (or terminate on a fatal default action).
                int switched = 0;
                r = signal_deliver_frame(sp, &switched);
                if (switched) return r;
                // A reschedule IPI may have been deferred while we were in the
                // syscall (irq_handler set resched_pending). Now that the
                // syscall has completed and no lock is held, honor it.
                cpu_local_t *c = cpu_local();
                if (c && c->resched_pending) {
                    c->resched_pending = 0;
#ifdef SMP_TRACE
                    uart_puts("[tr:exc] deferred resched honored on svc exit task=");
                    uart_puts(cur->name);
                    uart_puts("\n");
#endif
                    r = sched_yield_from_frame(sp);
                }
            }
            return r;
        }
        // SVC из EL1 (kernel_yield).
        return sched_yield_from_frame(sp);
    }

    // ---------- Data Abort из EL1 во время uaccess — recovery ----------
    uaccess_state_t *us = uaccess_state();
    if (ec == 0x25 && !from_el0 && us->active) {
        if (far >= us->start && far < us->end) {
            if ((esr & 0x3F) == 0x0F && ((esr >> 6) & 1)) {
                task_t *cur = sched_current();
                if (cur && task_ttbr0(cur) && user_cow_fault(cur, far))
                    return sp;
            }
            us->active = 0;
            uint64_t *f = (uint64_t *)sp;
            f[0x100 / 8] = us->recovery_elr;
            return sp;
        }
    }

    // ---------- Data Abort из EL0 ----------
    if (ec == 0x24 && from_el0) {
        uint32_t fsc = (uint32_t)(esr & 0x3F);
        int is_write = (int)((esr >> 6) & 1);

        // COW — только на write-fault уровня permission L3 (FSC=0x0F).
        // На любом другом FSC не пытаемся: mmu_cow_fault может вернуть 1
        // без реального изменения PTE, и мы уйдём в бесконечный retry.
        if (is_write && fsc == 0x0F) {
            task_t *cur = sched_current();
            if (cur && user_cow_fault(cur, far))
                return sp;   // retry инструкции
        }

        fault_report("Data", is_write, esr, far, elr);
        sched_mark_current_dead(0xDEAD0000ULL | fsc);
        return sched_yield_from_frame(sp);
    }

    // ---------- Instruction Abort из EL0 ----------
    if (ec == 0x20 && from_el0) {
        fault_report("Instr", 0, esr, far, elr);
        sched_mark_current_dead(0xDEAD0000ULL | (esr & 0x3F));
        return sched_yield_from_frame(sp);
    }

    // ---------- Прочее из EL0 — тоже убиваем, но логируем ----------
    if (from_el0) {
        fault_report("Other", 0, esr, far, elr);
        sched_mark_current_dead(0xDEAD0000ULL | ec);
        return sched_yield_from_frame(sp);
    }

    // ---------- Fault из ядра — panic ----------
    {
        char buf[640];
        int n = 0;
        uint64_t *f = (uint64_t *)sp;
        task_t *cur = sched_current();
        n += fmt_str(buf + n, "\n[kernel fault] cpu="); n += fmt_hex(buf + n, cpu_id());
        if (cur) {
            n += fmt_str(buf + n, " task="); n += fmt_str(buf + n, cur->name);
            n += fmt_str(buf + n, " state="); n += fmt_hex(buf + n, (uint64_t)cur->state);
            n += fmt_str(buf + n, " kbase="); n += fmt_hex(buf + n, cur->kstack_base);
        }
        n += fmt_str(buf + n, " cpuptr="); n += fmt_hex(buf + n, (uint64_t)(uintptr_t)cpu_local());
        n += fmt_str(buf + n, " sp="); n += fmt_hex(buf + n, sp);
        n += fmt_str(buf + n, " x20="); n += fmt_hex(buf + n, f[0xA0 / 8]);
        n += fmt_str(buf + n, " x21="); n += fmt_hex(buf + n, f[0xA8 / 8]);
        n += fmt_str(buf + n, " x22="); n += fmt_hex(buf + n, f[0xB0 / 8]);
        n += fmt_str(buf + n, " EC="); n += fmt_hex(buf + n, ec);
        n += fmt_str(buf + n, " ESR="); n += fmt_hex(buf + n, esr);
        n += fmt_str(buf + n, " ELR="); n += fmt_hex(buf + n, elr);
        n += fmt_str(buf + n, " FAR="); n += fmt_hex(buf + n, far);
        n += fmt_str(buf + n, "\n[halted]\n");
        buf[n] = 0;
        uart_puts(buf);
    }
    for (;;) __asm__ volatile("wfe");
}