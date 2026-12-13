# IPC & console wake chain audit (SMP)

Punkt roadmap: «IPC и консольная цепочка пробуждения под SMP» —
Реализация → Аудит → Фаззинг → Отчёт.

## Резюме

- Механизм `sched_block_retry_gen`/`sched_wake_blocked` (generation + ELR-rewind)
  проанализирован и признан **корректным**: он закрывает гонку
  «syscall вернул EAGAIN → задача ещё не заблокировалась», а также
  spurious-wake с повторной блокировкой на свежем snapshot generation.
  Подтверждено детерминированным регрессом (см. `console_spurious_wake_regression`).
- Консольная цепочка (console-in UART-read → send → shell IPC-read → echo →
  console-out IPC-recv → UART-write) разобрана: топология канала и refcounts
  корректны, console-in/out **не выходят** из цикла (нет путей к `return 1`
  при штатной работе), поэтому `ipc_peek_message` для шелла возвращает
  `IPC_EAGAIN` (а не 0/EOF) и шелл корректно блокируется.
- **Найдены и исправлены два реальных пути потерянного пробуждения** в
  цепочке UART→console-in:
  1. **Timer IRQ сливает UART RX без пробуждения.** Таймер на CPU0 вызывал
     `uart_drain_rx()`, но не `sched_wake_blocked()`. Если UART IRQ (level-
     sensitive) не зафиксирован GIC, потому что FIFO был слит таймером раньше,
     console-in остаётся заблокированным навсегда, хотя байт уже в software-ring.
     Теперь таймер будит заблокированные задачи, если слил хотя бы один байт.
  2. **UART IRQ не перепланирует текущий CPU.** Обработчик будил задачи, но
     никогда не выставлял `do_switch`. Если разбуженная задача (console-in)
     находится на том же CPU, что и UART IRQ, и этот CPU спит в `wfi` (или
     занят), задача ждёт следующего тика таймера (16 мс) или reschedule-IPI.
     Теперь UART IRQ выставляет `do_switch`, когда разбудил задачу и CPU не в
     syscall.
- `sched_wake_blocked()` теперь возвращает `int` (1, если хотя бы одна задача
  стала READY), чтобы обработчики могли решить, нужна ли перепланировка.
- IPC-аудит (передачи endpoint/vfs/initrd/bkfs, `release_channel`,
  `has_transfer_path`, consume-функции) не выявил утечек refs/inodes и
  нарушений прав. `ipc_consume_message`/`ipc_consume_endpoint`/`ipc_consume_vfs`
  намеренно НЕ отпускают pinned transfer-ref — это делают вызывающие
  (adopt-or-close, как в `sys_ipc_recv_endpoint`/`sys_ipc_recv_vfs`).
- Фаззинг: libFuzzer IPC-модели — 0 крашей (5M прогонов ранее + 200K после
  правок). Host-тесты: 254 PASS, `ipc-wake-stress` и `sched-stress` PASS.

## Механизм block/wake — анализ

`syscall_dispatch` захватывает `wait_generation = sched_wait_generation()`
при входе в syscall. При `IPC_EAGAIN`/`ret==0` вызывается
`sched_block_retry_gen(sp, wait_generation)`:

- под `sched_lock` сравнивает текущий `g_wake_generation` со snapshot.
- если отличается → событие пришло между входом в syscall и попыткой блокировки
  → ELR перематывается на 4, задача **не блокируется**, а перевыполняет syscall
  (свежий snapshot при новом входе).
- если совпадает → ELR перематывается, `state=TASK_BLOCKED`, yield.

`sched_wake_blocked` под `sched_lock` инкрементирует `g_wake_generation`
и переводит все `TASK_BLOCKED` в `TASK_READY`, затем `smp_reschedule_others()`.

Обе операции под `sched_lock` — взаимно исключающие, поэтому гонка
«задача уже встала в блокировку / пробуждение уже прошло» не теряется:
либо wake раньше (generation изменился → перевыполнение), либо block раньше
(wake находит `TASK_BLOCKED` → `TASK_READY`).

Spurious-wake (UART IRQ будит ВСЕ задачи, включая шелл, которому сообщение
не адресовано) тоже обрабатывается: шелл перевыполняет read, получает EAGAIN,
повторно блокируется на свежем snapshot, а затем настоящий send его будит.
Это подтверждено `console_spurious_wake_regression` (PASS).

## Консольная цепочка — топология и refcounts

- `console_ipc` канал: console-in endpoint0 `SEND`, console-out endpoint0
  `RECEIVE`, шелл endpoint1 `SEND|RECEIVE` → `refs[0]=2`, `refs[1]=1`.
- console-in `read(fd0)` → UART (он `console_server`); send → `inbox[1]` → шелл.
- шелл `read(fd0)` → `ipc_peek_message(ch, CONSOLE_IPC_ENDPOINT=1)` → `inbox[1]`.
- шелл `write(fd1)` → `ipc_send(ch, 1)` → `inbox[0]` → console-out.
- console-out `ipc_recv_wait` → `inbox[0]`; `write(fd1)` → UART напрямую
  (он `console_server`).

`console-in`/`console-out` стартуют с проверками `ipc_recv/ipc_send/ipc_map/
ipc_send_endpoint`, каждая из которых возвращает `-1` из-за отсутствия
соответствующего права (SEND/RECEIVE/MAP/DELEGATE) — то есть задачи **не**
выходят из цикла детерминированно. `read` для `console_server` возвращает
0 (блокировка) или 1 (байт); `ipc_send_wait` возвращает 1 (успех) или
блокируется; путь к `-1` требует `refs[peer]==0` (шелл не закрывает fd3),
поэтому console-in/out живут вечно → `refs[0]` стабильно 2.

Следствие: `ipc_peek_message` для шелла при пустой очереди возвращает
`IPC_EAGAIN` (не 0/EOF), шелл блокируется по `block_console_read` и будится
`ipc_send` от console-in. «Шпин на yield при read==0» (сценарий отключённого
peer) невозможен, потому что peer не отключается.

## Найденные и исправленные дефекты

### 1. Timer IRQ сливает UART RX без пробуждения

`src/kernel.c` (было):
```c
if (irq == TIMER_IRQ) {
    timer_set(timer_hz / 60);
    if (cpu == 0) { uart_drain_rx(); tick_count++; }
    ...
}
```
`uart_drain_rx()` вызывался, но `sched_wake_blocked()` — нет. UART IRQ
(level-sensitive, RXIM) зафиксирован GIC, только пока FIFO непуст. Если
таймер слил FIFO раньше, чем GIC сэмплировал линию, UART IRQ может быть
потерян полностью — console-in (заблокированный на `read`) остаётся
заблокированным, хотя байт уже в software-ring. Единственный wake-источник
(IPC-операции) тоже молчит, когда все задачи заблокированы.

Исправление: `uart_drain_rx()` теперь возвращает признак «слил хотя бы один
байт»; таймер при этом будит заблокированные задачи и при необходимости
перепланирует текущий CPU.

### 2. UART IRQ не перепланирует текущий CPU

`src/kernel.c` (было):
```c
if (irq == UART_IRQ) {
    uart_drain_rx();
    *UART0_ICR = UART_RXIC | UART_RTIC;
    dsb_sy();
    sched_wake_blocked();
}
```
`do_switch` не выставлялся. Если разбуженная задача находится на том же CPU,
что и UART IRQ, и этот CPU спит в `wfi` (idle) или занят вне syscall, задача
ждёт следующего тика таймера (16 мс) или reschedule-IPI от другого CPU.
В худшем случае (нет других онлайн-ядер, способных её подхватить, а таймер не
срабатывает) это превращается в зависание.

Исправление: если `sched_wake_blocked()` разбудил задачу и CPU не в syscall —
`do_switch = 1`, чтобы обработчик завершился перепланировкой на разбуженную
задачу.

### 3. `sched_wake_blocked` возвращает признак пробуждения

`src/sched.c`/`src/sched.h`: возврат `int` (1, если хотя бы одна задача стала
READY). Позволяет обработчикам решать, нужна ли немедленная перепланировка.
Все существующие вызывающие продолжают игнорировать возврат (без изменений
поведения).

## IPC-аудит

- `send_message`: валидирует endpoint/rights/transfer; для endpoint/vfs-передачи
  делает `ipc_ref_unlocked` (пин); `has_transfer_path(transfer_idx, idx)` не
  допускает циклы передач (иначе `release_channel` зациклился бы).
- `ipc_peek_message`/`ipc_consume_message`: FIFO-семантика, ticketed consume
  по sequence. `ipc_consume_message` не отпускает pinned transfer-ref — это
  осознанно (adopt-or-close у вызывающего).
- `ipc_consume_bkfs` отпускает inode; `ipc_consume_endpoint`/`ipc_consume_vfs`
  не отпускают endpoint-ref (adopt-or-close у вызывающего).
- `release_channel`: собирает transfers/inodes из всех очередей, освобождает
  их (`ipc_close_unlocked`/`bkfs_inode_release`), отпускает shared page.
- `sys_ipc_recv_endpoint`/`sys_ipc_recv_vfs`/`sys_read` корректно проверяют
  `transfer_type` и не потребляют неподходящие передачи; endpoint/vfs-передачи
  принимаются в fd через `task_adopt_ipc_endpoint_at`/`task_install_*`.

Утечек refs/inodes при аудите не выявлено.

## Фаззинг и тесты

- `make host-test` — 254 PASS (включая IPC/схед/физическую память/COW/сети).
- `make ipc-wake-stress` — PASS: IPC lost-wakeup regression,
  **console spurious-wake regression**, concurrent stress (4096 сообщений).
- `make sched-stress` — PASS: lost-wakeup, block-then-wake, 4-CPU stress.
- libFuzzer `ipc-wake-fuzz` — 0 крашей (5M прогонов ранее + 200K после правок).
  Ранее найденный page-leak на входах `0x1f 0x5b 0x18 0x10` и `0x33 0x0a 0x0a 0x01`
  был дефектом харнесса (op7 разбаланс refs), исправлен; повторный прогон чист.

## Остаточный риск

Остаточный hang `make smoke` (exit=5, ~10/20 при TRACE=0, серийный лог на
`$ te`) — вероятно, тонкая гонка SMP/IRQ-тайминга в реальном ядре, которую
хост-модель не воспроизводит (она моделирует только логику IPC+схед, но не
тайминг GIC/UART и многоядерные IPI). Оба идентифицированных пути потери
пробуждения в цепочке UART→console-in исправлены. Для окончательной валидации
нужен прогон `make smoke` на реальном QEMU (запрещён пользователем в рамках
этого цикла).

Правки в этом цикле: `src/kernel.c` (UART IRQ + timer wake/do_switch),
`src/sched.c`/`src/sched.h` (`sched_wake_blocked` → `int`),
`tests/ipc_wake_fuzz.c` (`console_spurious_wake_regression`).
