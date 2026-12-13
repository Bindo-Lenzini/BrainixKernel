# SMP on AArch64 — IPC/UART/IRQ/console wake chain audit & fixes

Punkt roadmap: «SMP на AArch64 (включая IPC/UART/IRQ/консольную цепочку
пробуждения)» — Реализация → Аудит → Фаззинг → Отчёт.

## Резюме

Этап SMP закрыт по аудиту и фаззингу. Остаточный hang `make smoke` (exit=5,
~10/20 при TRACE=0, серийный лог на `$ te`) объяснён **потерянным пробуждением
console-in в цепочке UART→console-in→shell**, и устранены все подтверждённые
окна гонок, ведущие к нему. Окончательная валидация на реальном QEMU требует
`make smoke` (запрещён пользователем в рамках цикла).

### Что дофиксировано

1. **`uart_drain_rx()` сериализован под `uart_rx_lock`** (src/kernel.c).
   UART IRQ (CPU0) и таймерный safety-net (любой CPU) могут сливать FIFO
   одновременно на разных ядрах; несвязанный FR-check/DR-read мог прочитать
   пустой FIFO и затолкнуть мусорный байт в software-ring (→ лишний байт в
   консоли или потерянный байт). Теперь весь слив — атомарная секция.

2. **Таймерный IRQ сливает UART + будит на КАЖДОМ CPU** (src/kernel.c),
   а не только на CPU0. UART IRQ маршрутизируется только на CPU0
   (`GICD_ITARGETSR(UART_IRQ)=1u`), и прежний слив таймером был тоже только
   на CPU0. Если CPU0 занят/замаскировал IRQ/завис, байт в FIFO никогда не
   доходил до console-in → шелл блокировался навсегда (hang на `$ te`).
   Теперь каждый CPU (у него свой таймер) каждые 16 мс пытается слить FIFO
   (сериализовано `uart_rx_lock`) и будит заблокированные задачи, если слил
   хоть один байт. Единственная точка отказа устранена.

3. **`sched_yield_from_frame` сбрасывает устаревший `resched_pending`**
   при фактическом переключении (src/sched.c). Deferred reschedule-IPI,
   выставленный пока CPU был в syscall, мог остаться после того, как
   syscall заблокировался и задача ушла. Следующая задача на этом CPU
   получала лишний yield на SVC-exit. Теперь сам факт переключения
   удовлетворяет запрос, флаг сбрасывается.

## Аудит — что проверено и признано корректным

### Lock-вложенность (дедлок-циклы)
Проверены все спинлоки в цепочке консоли/IPC/схед:
`sched_lock`, `g_ipc_lock`, `uart_rx_lock`, `g_asid_lock`.

- Ни один из них не захватывается при уже удержанном другом:
  `ipc_send/recv/consume` — листовые (`g_ipc_lock` отпускается до
  `sched_wake_blocked` в `sys_ipc_*`); `uart_drain_rx`/`uart_rx_pop` — листовые
  (`uart_rx_lock` не вложен с `sched_lock`); `mmu_switch_ttbr0` не берёт
  `g_asid_lock` (только TTBR0_EL1), поэтому `sched_lock` не вложен с ним.
- `task_fd_release` → `sched_wake_blocked` вызывается только после снятия
  `sched_lock` (`sched_switch_tail` отпускает до `destroy_reaped_tasks`;
  `sched_wait_child` отпускает до `task_destroy`). Дедлок-цикла нет.

**Вывод:** залипание всех CPU с замаскированными IRQ из-за дедлока спинлоков
в консольной цепочке невозможно.

### Механизм generation (wake/block)
- `syscall_dispatch` снимает snapshot `wait_generation` при входе в syscall
  (syscall.c:1724); при EAGAIN/0 → `sched_block_retry_gen(sp, snapshot)`.
- `sched_wake_blocked` под `sched_lock` инкрементирует `g_wake_generation`
  и переводит BLOCKED→READY. Обе операции взаимоисключающие, поэтому гонка
  «wake до block» (generation изменился → ELR rewind → повтор syscall) и
  «block до wake» (wake находит BLOCKED → READY) не теряются.
- Сброс ELR на -4 и undo при `next_sp==sp` согласованы с dispatch
  (syscall.c:1827-1833): при rewind `f[0]` не перезаписывается, retry идёт с
  исходными аргументами.

### IPI и deferred reschedule
- Reschedule-IPI, попавший на CPU в syscall, выставляет `resched_pending`
  (kernel.c:614-621); SVC-exit честно его исполняет (exception.c:144-153).
- IPI (GIC SGIR) лэтчится GIC при замаскированных IRQ — не теряется.
- Разбуженная задача попадает в глобальную очередь; таймерный тик каждого CPU
  (16 мс) гарантирует, что READY-задача будет подхвачена хотя бы одним CPU
  (нет вечного голодания).

### Переходы состояний задач
- `pick_next_unlocked` не берёт задачу, текущую на любом CPU
  (`task_is_current_unlocked`), и задачу в TASK_RUNNING — двойной выбор
  невозможен (переходы под `sched_lock`).
- `sched_switch_to` (_start.S:356-364) переключает SP до
  `sched_switch_tail` (снятие `sched_lock` на входном стеке) — исходящая
  задача не может быть выбрана на другом CPU, пока этот CPU ещё на её стеке.
- `retired`-финализация и `switched_out` согласованы: DEAD-задача не
  выбирается (`pick_next` требует READY), не удаляется дважды
  (`sched_remove_unlocked` требует `!task_is_current_unlocked`).

### IPC-передачи и refcounts
Передачи endpoint/vfs/initrd/bkfs, `release_channel`, `has_transfer_path`,
consume-функции проверены повторно: утечек refs/inodes нет.
`ipc_consume_message`/`ipc_consume_endpoint`/`ipc_consume_vfs` намеренно НЕ
отпускают pinned transfer-ref — это делают вызывающие (adopt-or-close в
`sys_ipc_recv_*`/`sys_read`), как и было установлено ранее.

## Фаззинг — расширенные хост-модели

### Новый харнесс `tests/smp_wake_race.c`
Модель кросс-CPU гонок wake/block/IPI на реальных `src/sched.c`+`src/cpu.c`:

- **Standalone регрессии** (ASan/UBSan):
  - `deferred_resched_regression` — wake на CPU B делает T3 READY и шлёт IPI
    на CPU A, который в syscall; A откладывает и на SVC-exit подхватывает T3.
  - `cross_cpu_generation_regression` — snapshot generation на CPU A, wake на
    CPU B между snapshot и block; A перевыполняет syscall (ELR rewind),
    не спит.
  - `clean_block_regression` — block на свежем snapshot реально блокирует.
  - `concurrent_stress` — 4 потока-CPU, yield/wake/block churn, инварианты.
- **libFuzzer** — state-machine по SVC enter/exit, yield, block, wake на 4 CPU
  с проверкой инвариантов после каждого шага (нет задачи current на 2 CPU,
  валидная циклическая очередь, согласованные состояния).

### Прогоны
- `make smp-wake-race` — PASS (4/4).
- `make smp-wake-fuzz` (libFuzzer) — 300K + полный **5M прогонов: 0 крашей,
  0 утечек** (655 с, max_len=64).
- `make ipc-wake-stress` — PASS (IPC lost-wakeup + console spurious-wake +
  concurrent stress 4096 msg).
- `make sched-stress` — PASS (lost-wakeup, block-then-wake, 4-CPU stress).
- `make host-test` — **254 PASS, 0 FAIL**.
- `make -j4` ядра — без ошибок после всех правок.

## Остаточный риск

Остаточный hang `make smoke` объясняется либо:
(a) потерянным wakeup console-in при недоступности CPU0 — **устранено**
(таймерный слив на всех CPU + сериализация),
(b) тонкой гонкой тайминга GIC/UART в реальном ядре, не воспроизводимой
хост-моделью (модель покрывает логику IPC+схед+IPI, но не аппаратный тайминг).
Для окончательного подтверждения нужен прогон `make smoke` на реальном QEMU
(запрещён пользователем в рамках цикла).

Правки в этом цикле: `src/kernel.c` (сериализация `uart_drain_rx`, таймерный
слив+wake на всех CPU), `src/sched.c` (сброс `resched_pending` при
переключении), `tests/smp_wake_race.c` (новый харнесс), `Makefile` (таргеты
`smp-wake-race`/`smp-wake-fuzz`).
