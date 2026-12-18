# Hardware memory protection

This document describes the memory-protection features behind Roadmap 2.0
item 4: **SMMUv3 stage-2 DMA isolation, pointer authentication (PAC), memory
tagging (MTE) and PAN**. The status is **"Complete (core)"**: the SMMU and PAC
paths are implemented and exercised by the QEMU smoke test; MTE is detected and
reported but tag checking is intentionally not enabled yet.

The boot line reports what the current CPU supports:

```
  CPU hardening: PAC=on (FEAT_PAuth=yes) MTE=1
```

## 1. PAN — the privileged-access-never bug class

On ARMv8.1+ the CPU can advertise `FEAT_PAN`. When `SCTLR_EL1.SPAN=0`, every
exception entry sets `PAN`, so EL1 cannot read or write user pages unless the
kernel explicitly clears it. `src/mmu.c` enables this (`mmu_pan_enable`) when
`ID_AA64MMFR1_EL1.PAN` is present.

This means **every kernel path that touches a user pointer must go through
`copy_from_user`/`copy_to_user` (or bracket the access with `mmu_pan_off` /
`mmu_pan_on`)**. The original tree passed on `-cpu cortex-a72` (no PAN) but
faulted on `-cpu max` with a data abort in the iovec validator and in the
PI-futex atomics. The fixes are part of this work:

- `sys_readv`/`sys_writev` validate the iovec array through
  `copy_from_user`, not by dereferencing `iov[i]` directly
  (`iovec_validate_user` in `src/syscall.c`).
- The futex PI compare-and-swap runs with PAN temporarily cleared
  (`user_cas_u32`), and `SCTLR_EL1.SPAN=0` re-arms PAN on any exception entry
  so a preemption inside that window cannot leak an unprivileged access into
  the interrupted task.
- `copy_from_user`/`copy_to_user` (`src/uaccess.S`) clear PAN for the copy and
  restore it on both the success and the recovery path.

The smoke test runs with `-cpu max,pauth=on`, so PAN is present and this
discipline is continuously exercised. `-cpu cortex-a72` (no PAN) remains a
useful NOP-path check.

## 2. PAC — pointer authentication (FEAT_PAuth)

### Kernel frames

The kernel is compiled with `-mbranch-protection=pac-ret`, so every function
signs its return address with APIA on entry and authenticates it before
returning.

- `src/pauth.S:pac_init_boot` derives a per-boot 128-bit key from
  `CNTPCT_EL0`, `CNTFRQ_EL0` and the boot stack pointer, installs it as
  `APIAKeyLo/Hi_EL1`, sets `SCTLR_EL1.EnIA`, and publishes the key in
  `g_pac_kernel_key`.
- Every secondary CPU installs the same key (`pac_init_secondary`) before it
  runs C code. A task that migrates between CPUs therefore still authenticates
  the frames on its kernel stack.
- `pac_enable` never returns through an authenticated `ret`: it exits with
  `br x30`, because it flips the bit that changes the meaning of every
  compiler-generated `autiasp`.

Detection accepts either `ID_AA64ISAR1_EL1.APA` or `.API` as evidence of
pointer authentication (Linux does the same). Real CPUs set `APA`; QEMU's TCG
IMPDEF algorithm reports its feature bitmask in `API` and leaves `APA` zero, so
requiring both fields would have disabled PAC under QEMU.

### User frames

Userland is compiled with the same `-mbranch-protection=pac-ret` flag and signs
with a **per-task** APIA key:

- `task_t.pac_lo`/`pac_hi` live at offsets 0 and 8 (enforced by
  `_Static_assert` in `src/pac.c`, because the exception vectors load them
  directly).
- `task_create` fills them from `random_u64()`; `fork` and thread clone inherit
  them so a copied user stack with signed return addresses still authenticates.
- `SAVE_FULL_FRAME` (`src/_start.S`) installs the shared kernel key on an
  exception from EL0, before any C code can sign a frame.
- `RESTORE_FULL_FRAME` installs the current task's key when `SPSR_EL1.M` says
  the return is to EL0; kernel returns keep the kernel key. The user and kernel
  privilege levels therefore never share an APIA key.
- `AT_HWCAP` advertises `HWCAP_PACA|HWCAP_PACG` and `AT_HWCAP2` advertises
  `HWCAP2_MTE` when the CPU supports them.

`-cpu max,pauth=on` is the CI configuration, so the smoke test exercises the
signed kernel and user paths (`CPU hardening: PAC=on`).

## 3. SMMUv3 — stage-2 DMA isolation

`src/smmu.c` drives the ARM SMMUv3 described by the device tree. The design is:

1. **Boot:** install a linear stream table with every STE in `BYPASS`, a
   command queue and an event queue. Boot-time virtio probing happens before
   the EL0 drivers exist, so it is unaffected.
2. **Driver start/restart:** the first time a supervised driver is granted its
   MMIO capability (`smmu_bind_task_caps`, called for the first start and every
   reincarnation), the kernel resolves the BAR to a PCI requester ID and
   switches that stream to stage-2 translation (`CFG=S2_TRANS`) with a private
   stage-2 table. Only real PCI drivers own streams; `compositord` and
   `captest` hold device BAR capabilities but set `svc_authority_t.smmu_bind =
   0` and never bind.
3. **DMA windows:** `smmu_dma_add` identity-maps exactly the physical ranges a
   driver was granted (`CAP_TYPE_SBUF` DMA regions and, for `gpud`, the
   `CAP_TYPE_DMA_BUF` framebuffer) into every stream the task owns. The
   bookkeeping is owner-aware (`task_id` dedupe, idempotent re-install), so a
   range shared by two tasks is mapped once and released only when the last
   owner drops it.
4. **Faults:** the event queue is polled from CPU0's timer path only when the
   interrupted context is not in a syscall, every fourth tick. A stage-2
   translation fault decodes the stream and the read/write direction, kills the
   owning service (`sched_kill_task`), and the supervisor reincarnates it with
   the same bounded authority. A task is killed at most once per poll.
5. **Teardown:** `smmu_unbind_task` clears the stage-2 mappings and returns the
   stream to `BYPASS`, so an in-flight device access during reset cannot
   fault-loop.

The virtio drivers negotiate `VIRTIO_F_ACCESS_PLATFORM`, so the device uses
the SMMU-provided addresses rather than physical addresses. `gpud` also maps
its cursor backing page through the SMMU (`gpu_map_cursor_smmu`).

The smoke test injects a fault (`smmufault`) and requires
`BRAINIX_SMMU_FAULT_OK`; the normal boot requires
`BRAINIX_GUEST_SECURITY_OK` with all services alive.

## 4. MTE — memory tagging (detected only)

`ID_AA64PFR1_EL1.MTE` is read at boot (`mte_supported()`), printed on the
hardening line, and advertised through `AT_HWCAP2` (`HWCAP2_MTE`). **Tag
checking is not enabled**: doing so requires TBI-aware user mappings, tagged
stacks and a tagged allocator throughout the ABI, which is a separate, larger
change. Reporting the capability without enabling it is deliberate — a program
can detect MTE, but the kernel does not yet promise tag-checked memory.

## 5. Validation matrix

| Configuration | PAN | PAC | MTE | Result |
| --- | --- | --- | --- | --- |
| `-cpu cortex-a72` | no | no (NOP path) | no | `SMOKE_OK`, `BRAINIX_GUEST_SECURITY_OK` |
| `-cpu max,pauth=on` (CI) | yes | on | reported | `SMOKE_OK`, `BRAINIX_GUEST_SECURITY_OK`, `PAC=on` |
| `smmufault` injection | yes | on | reported | `BRAINIX_SMMU_FAULT_OK`, driver reincarnated |

## 6. Deferred work

- MTE tag checking (section 4).
- SMMU PRI/PASID, per-device VMIDs beyond the current allocation, and a
  two-level stream table for large RID spaces (the current table is linear).
- PAC on the EL0 signal trampoline and `setjmp`/`longjmp` interactions: the
  current ABI relies on the compiler's `pac-ret` only, not on signed function
  pointers or `pacga`.
- Real-hardware validation of PAN/PAC/MTE/SMMU; see `docs/PORTING.md`.
