# Porting BrainixKernel to real ARM64 hardware

BrainixKernel currently boots on the QEMU `virt` machine. No physical board has
been validated yet, so **Roadmap 2.0 item 2 is "Complete (core)": the kernel
discovers its platform from the device tree, prints a board identity line at
boot, and the assumptions that still need per-board work are listed below.**
This document is the bring-up guide for the first real board.

The boot smoke test (`make smoke`, `scripts/smoke.py`) is the acceptance test:
the kernel must reach `SMOKE_OK` with `BRAINIX_GUEST_SECURITY_OK` on the board,
just as it does under QEMU.

## 1. Boot contract

`_start` (in `src/_start.S`) is entered with:

| Register | Meaning |
| --- | --- |
| `x0` | physical address of the flattened device tree (DTB) |
| `PC` | `0x40080000` (the `.boot` section's link address) |
| `CurrentEL` | EL2 or EL1 |
| `MMU` | off, `DAIF` masked by the stub |

The stub drops from EL2 to EL1 with `HCR_EL2 = 0x80000000`, installs a 1 GiB
identity block map, enables the MMU, and branches to the high virtual address.
`x0` is preserved and becomes the `dtb` argument to `kernel_main`.

The image is linked at:

- `.boot` at physical/virtual `0x40080000` (executed with the MMU off);
- the rest of the kernel at `0xFFFF000000000000 + PA`, with the physical
  address immediately following `.boot`.

The current image is a raw `objcopy -O binary` blob, not an ELF or a UEFI
application. A board port must either load the blob at `0x40080000` or adapt
`linker.ld` and `_start` to a real bootloader (U-Boot `booti`, TF-A, etc.).

## 2. Device tree nodes the kernel consumes

All discovery goes through `src/dtb.c`; there are no hard-coded board names.
The boot log prints:

```
  DTB model: <root model>
  DTB root compatible: <first compatible string>
```

Required / consumed properties:

| Node | Property | Used for |
| --- | --- | --- |
| `/memory` | `reg` | physical RAM banks (`physmem`) |
| `/cpus/cpu@N` | `reg` (MPIDR) | logical CPU ids and PSCI targets |
| `/psci` | `method` = `hvc` or `smc` | secondary CPU startup |
| `/pci@...` | `compatible = "pci-host-ecam-generic"`, `reg` | PCIe ECAM base/size |
| `/smmuv3@...` | `compatible = "arm,smmu-v3"`, `reg`, `interrupts` | SMMUv3 stage-2 DMA isolation |

If the root model or compatible strings are unexpected, check them first: the
kernel does not match on them, but they tell you whether the firmware handed
over the device tree you think it did.

## 3. Fixed platform assumptions that still need porting

These addresses are compiled in and are the actual porting work. They are all
QEMU `virt` values.

### RAM base

`src/mmu.c` (`build_ttbr1`, `L3_PA_BASE`) maps:

| PA range | Mapping |
| --- | --- |
| `0x00000000`–`0x40000000` | Device-nGnRnE (low MMIO) |
| `0x40000000`–`0x44000000` | 4 KiB pages, W^X-tracked kernel image window |
| `0x44000000`–`0x80000000` | 2 MiB kernel-RW blocks |
| `0xC0000000`–`0x100000000` | Device-nGnRnE (SMMUv3 and other MMIO) |
| `0x4000000000`–... | Device-nGnRnE (PCIe ECAM) |

The kernel therefore assumes **RAM starts at `0x40000000`**, that the image
fits in the first 64 MiB (the 4 KiB W^X window), and that the MMIO windows are
where QEMU puts them. To port:

1. Make `L3_PA_BASE`/`L3_PA_END` and the `l2_hi_ram` base follow
   `dtb_get_ram_banks()` instead of the fixed `0x40000000`.
2. Move `KERNEL_VA_OFFSET` mapping of the kernel image to the board's RAM base.
3. Re-check the boot block map in `_start.S` (`boot_l1`) — it is also fixed to
   `0x40000000`.
4. Keep `USER_VA_LIMIT` (`0x0000800000000000`) below the start of the kernel's
   high half; user and kernel share TTBR0/TTBR1 split at 256 TiB.

### UART

`src/kernel.c` and `src/_start.S` hard-code the PL011 at `0x09000000`. A board
with a different UART (or an SBSA UART at another address) needs:

- `UART0_BASE` in `src/kernel.c`;
- the `PUTC`/`PUTCH` macros in `src/_start.S` (these run before the DTB is
  parsed, so the early console cannot be DTB-driven without a larger
  rework);
- the UART interrupt wiring if the console is interrupt-driven.

### GIC

`src/kernel.c` and `src/smp.c` hard-code a **GICv2** distributor at
`0x08000000` and CPU interface at `0x08010000`, and the generic-timer PPI is
IRQ 30 (`TIMER_IRQ`). A GICv3/GICv4 board needs a new interrupt controller
driver and a different timer PPI; the rest of the kernel talks to the GIC only
through `gic_init`, `gic_enable`, `gic_ack`, `gic_eoi` and the IPI helpers.

### PSCI and secondary CPUs

`src/smp.c` uses `PSCI_CPU_ON` (64-bit function id `0xC4000003`) with the
conduit selected from `/psci/method`. The secondary entry point is
`smp_secondary_entry`, which expects the logical CPU id in `x0`. Boards whose
firmware does not implement PSCI need a platform-specific spin-table or
parking-protocol bring-up.

### PCIe

`dtb_get_pci_ecam()` returns the ECAM as a kernel virtual address. The virtio
drivers (`blkd`, `netd`, `inputd`, `gpud`) are PCI function drivers; a board
without PCIe cannot run them as-is. The SMMUv3 driver (`src/smmu.c`) assumes
the linear stream-table layout described in `docs/HARDENING.md` and the QEMU
`arm-smmuv3` register layout.

## 4. CPU features

The kernel requires ARMv8-A AArch64 with:

- a generic timer (`CNTPCT_EL0`, `CNTFRQ_EL0`, EL1 physical timer);
- GICv2 (see above);
- optional: `FEAT_PAN`, `FEAT_PAuth`, `FEAT_MTE`, `FEAT_SMMUv3`.

Optional features are detected at runtime and reported on the boot line:

```
  CPU hardening: PAC=on (FEAT_PAuth=yes) MTE=1
```

- **PAN** (ARMv8.1): when present the kernel enables `SCTLR_EL1.SPAN=0` and
  clears PAN only around `copy_from_user`/`copy_to_user` and the futex
  atomics. A CPU without PAN takes the NOP path.
- **PAC** (ARMv8.3): when present the kernel installs a per-boot APIA key,
  enables `SCTLR_EL1.EnIA`, signs kernel frames with `pac-ret`, and swaps a
  per-task EL0 key on exception entry/exit. See `docs/HARDENING.md`.
- **MTE**: detected and reported (`ID_AA64PFR1_EL1.MTE`, `HWCAP2_MTE`) but tag
  checking is **not** enabled; see `docs/HARDENING.md`.

## 5. Bring-up checklist

1. Load the kernel blob at `0x40080000` with the DTB address in `x0`.
2. Confirm the early UART output appears. If it is silent, the problem is the
   UART address or the boot memory map, not the C kernel.
3. Confirm `DTB model` / `DTB root compatible` match the board.
4. Confirm `RAM banks` and `total pages` are non-zero and sane.
5. Confirm `PSCI conduit=` and that all expected logical CPUs come online.
6. Run the full smoke path: `BRAINIX_BKFS_READY`, the `[posix]` suites,
   `BRAINIX_GUEST_SECURITY_OK`, `SMOKE_OK`.
7. If DMA drivers are enabled, confirm `[smmu] stage-2 DMA isolation active`
   and that a `smmufault` injection is caught (`BRAINIX_SMMU_FAULT_OK`).

## 6. Known gaps for a real board

- The kernel is a raw binary with a fixed load address; there is no ELF/UEFI
  loader yet.
- RAM base, UART and GIC addresses are fixed (section 3).
- The framebuffer is a kernel-allocated VMO, not a DTB `simple-framebuffer`
  or a display-controller driver; a board needs a KMS/display driver before
  the GUI works.
- The SMMUv3 driver is QEMU-shaped (linear stream table, 2-level stage-2,
  no PRI/PASID); see `docs/HARDENING.md`.
- No ACPI support: the platform must provide a DTB.
