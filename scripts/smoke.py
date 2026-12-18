#!/usr/bin/env python3
import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


BOOT_MARKER = b"BRAINIX_BOOT_OK:"
SELFTEST_START = b"BRAINIX_SELFTEST_START:"
SELFTEST_OK = b"BRAINIX_SELFTEST_OK:"
SELFTEST_FAIL = b"BRAINIX_SELFTEST_FAIL:"
UACCESS_OK = b"BRAINIX_UACCESS_SELFTEST_OK"
CREDENTIALS_OK = b"BRAINIX_CREDENTIAL_SELFTEST_OK"
CONSOLE_SERVER_READY = b"BRAINIX_CONSOLE_SERVER_READY"
USER_SHELL_READY = b"Brainix user-shell v0.4"
GUEST_SECURITY_OK = b"BRAINIX_GUEST_SECURITY_OK"
GUEST_SECURITY_FAIL = b"BRAINIX_GUEST_SECURITY_FAIL"
SMP_BOOT_OK = b"BRAINIX_SMP_BOOT_OK: online=4 sched=1"
SMP_STRESS_OK = b"BRAINIX_SMP_STRESS_OK"
SMP_STRESS_FAIL = b"BRAINIX_SMP_STRESS_FAIL"
# EL0 driver pilot (uartd): first instance runs and faults once to prove a
# crashing user driver is isolated from the kernel; the Reincarnation
# Supervisor restarts it with the same bounded MMIO authority.
DEVDRIVER_RUNNING = b"BRAINIX_DEVDRIVER_RUNNING"
DEVDRIVER_CRASHED = b"BRAINIX_DEVDRIVER_CRASHED"
DEVDRIVER_RESTARTED = b"BRAINIX_DEVDRIVER_RESTARTED"

# EL0 virtio-net driver (netd): the driver must start and register its frame
# channel, the deferred netboot task must bring the network up (DHCP/ARP/ping
# through the netd ring), so the CI proves the whole kernel<->netd data path.
NETD_RUNNING = b"BRAINIX_NETD_RUNNING"
NETBOOT_UP = b"[netboot] network up"

# EL0 virtio-blk driver (blkd): the driver must start and register its
# request/response channel, and the deferred blkboot task must mount BKFS
# through it, so the guest security test (which opens a BKFS file) runs against
# a real disk serviced by a user-space driver.
BLKD_RUNNING = b"BRAINIX_BLKD_RUNNING"
BKFS_READY = b"BRAINIX_BKFS_READY"

# Runtime CSpace/revocation validation gate (captest): the kernel mints a
# CAP_TYPE_SERVICE capability into captest, which derives an attenuated child,
# proves derivation cannot escalate, revokes a subtree and verifies the
# generation-tagged handles go stale — the user-visible half of the CSpace
# validation gates (the host cap tests cover the model in depth).
CAP_VALIDATION_OK = b"BRAINIX_CAP_VALIDATION_OK"
CAP_VALIDATION_FAIL = b"BRAINIX_CAP_VALIDATION_FAIL"

# EL0 virtio-input driver (inputd): inputd must start, register its event
# channel with the kernel, and post its RUNNING marker. The GUI drains the ring
# each frame; the driver is supervised like netd/blkd and reincarnates on crash.
INPUTD_RUNNING = b"BRAINIX_INPUTD_RUNNING"

# EL0 virtio-gpu driver (gpud): gpud must start, attach the kernel-owned
# framebuffer as the scanout backing, register its flush channel with the
# kernel, and post its RUNNING marker. The GUI draws into the framebuffer and
# posts flush rectangles to the ring; the driver is supervised like the others.
GPUD_RUNNING = b"BRAINIX_GPUD_RUNNING"

# First successful framebuffer flush: proves gpud actually performs a
# TRANSFER_TO_HOST_2D + RESOURCE_FLUSH (device responds OK), not merely that it
# registered. A blank/dead GPU would hang on GPUD_FLUSH_OK.
GPUD_FLUSH_OK = b"BRAINIX_GPUD_FLUSH_OK"
GPUD_FLUSH_FAIL = b"BRAINIX_GPUD_FLUSH_FAIL"

# Per-driver crash/reincarnation gate (drvcrash task): after boot is stable and
# the early smoke checks have settled, the kernel arms netd/blkd/inputd/gpud to
# self-fault one at a time and verifies the Reincarnation Supervisor reincarnates
# each with the same bounded authority (fresh ring + advanced generation). This
# proves every EL0 driver, not just uartd, survives a crash and restarts with
# unchanged rights.
DRV_CRASH_OK = b"BRAINIX_DRV_CRASH_OK"
DRV_CRASH_FAIL = b"BRAINIX_DRV_CRASH_FAIL"

# SMMU hardware fault gate (smmufault task): queue a KMS present whose backing
# PA is outside the GPU stream's stage-2 windows, then require a real SMMU event
# (fault counter advanced) and a reincarnated gpud. Proves device DMA cannot
# escape the capability-bounded window even when the driver asks it to.
SMMU_FAULT_OK = b"BRAINIX_SMMU_FAULT_OK"
SMMU_FAULT_FAIL = b"BRAINIX_SMMU_FAULT_FAIL"

# Human-readable marker names, used for SMOKE_DIAGNOSTIC on a timeout. The
# "guest_fail" / "selftest_start" entries are only reported as *missing* when
# they genuinely never appeared; they are never expected to co-occur.
MARKERS = [
    ("boot", BOOT_MARKER),
    ("selftest_start", SELFTEST_START),
    ("selftest_ok", SELFTEST_OK),
    ("uaccess", UACCESS_OK),
    ("credentials", CREDENTIALS_OK),
    ("smp", SMP_BOOT_OK),
    ("console", CONSOLE_SERVER_READY),
    ("shell", USER_SHELL_READY),
    ("blkd", BLKD_RUNNING),
    ("bkfs", BKFS_READY),
    ("cap_validation", CAP_VALIDATION_OK),
    ("inputd", INPUTD_RUNNING),
    ("gpud", GPUD_RUNNING),
    ("gpud_flush", GPUD_FLUSH_OK),
    ("guest_ok", GUEST_SECURITY_OK),
    ("drv_crash", DRV_CRASH_OK),
    ("smmu_fault", SMMU_FAULT_OK),
]


def print_diagnostic(log_data):
    """Print which expected markers never arrived plus the serial tail.

    Written with sys.stderr.write so a large serial log is not materialised as
    one giant formatted line.
    """
    missing = [name for name, marker in MARKERS if marker not in log_data]
    print("SMOKE_DIAGNOSTIC: missing=" + ",".join(missing), file=sys.stderr)
    sys.stderr.write("SMOKE_DIAGNOSTIC: serial_tail (last 4096 bytes):\n")
    sys.stderr.write(bytes(log_data[-4096:]).decode("utf-8", errors="replace"))
    if not log_data:
        sys.stderr.write("\n")


def run_smoke(args, log_path, serial_socket_path):
    """Run the headless QEMU boot test and return the smoke exit code.

    All of the read/verify logic lives here so it can `return` its result
    code directly. QEMU/serial teardown happens in this function's `finally`
    without a `return`, so cleanup can no longer mask an earlier result.
    Publishing the log and removing the socket dir are owned by the caller.
    """
    command = [
        args.qemu,
        "-M", "virt,gic-version=2",
        "-cpu", args.cpu,
        "-smp", "4",
        # Keep the headless CI guest lightweight; the graphical VM uses 2 GiB.
        "-m", "512M",
        "-device", "arm-smmuv3,primary-bus=pcie.0,stage=2,smmu_per_bus=off",
        "-device", "virtio-gpu-pci,iommu_platform=on",
        "-device", "virtio-keyboard-pci,iommu_platform=on",
        "-device", "virtio-tablet-pci,iommu_platform=on",
        "-drive",
        "id=disk0,file={},format=raw,if=none,snapshot=on".format(args.disk.resolve()),
        "-device", "virtio-blk-pci,drive=disk0,disable-legacy=on,iommu_platform=on",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-pci,netdev=net0,disable-legacy=on,iommu_platform=on",
        "-serial", "unix:{},server=on,wait=on".format(serial_socket_path),
        "-monitor", "none",
        "-display", "none",
        "-no-reboot",
        "-kernel", str(args.kernel.resolve()),
    ]

    process = None
    serial = None
    log_data = bytearray()
    try:
        try:
            process = subprocess.Popen(
                command,
                cwd=str(Path(__file__).resolve().parents[1]),
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
        except FileNotFoundError:
            print("SMOKE_FAIL: QEMU_NOT_FOUND: {}".format(args.qemu), file=sys.stderr)
            return 3
        except OSError as error:
            print("SMOKE_FAIL: QEMU_START_FAILED: {}".format(error), file=sys.stderr)
            return 3

        deadline = time.monotonic() + args.timeout
        connect_deadline = min(deadline, time.monotonic() + 15)
        while serial is None and time.monotonic() < connect_deadline:
            if process.poll() is not None:
                error_output = process.stderr.read().decode("utf-8", errors="replace").strip()
                print(
                    "SMOKE_FAIL: QEMU_EXITED_BEFORE_SERIAL (exit={})".format(
                        process.returncode
                    ),
                    file=sys.stderr,
                )
                if error_output:
                    print(error_output, file=sys.stderr)
                return 4
            try:
                serial = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                serial.settimeout(0.1)
                serial.connect(str(serial_socket_path))
            except OSError:
                if serial is not None:
                    serial.close()
                serial = None
                time.sleep(0.1)

        if serial is None:
            print("SMOKE_FAIL: QEMU_SERIAL_CONNECT_FAILED", file=sys.stderr)
            return 4

        guest_test_sent = False
        smpstress_sent = False
        drvcrash_sent = False
        smmufault_sent = False
        while time.monotonic() < deadline:
            try:
                chunk = serial.recv(4096)
            except socket.timeout:
                chunk = b""
            except OSError as error:
                print("SMOKE_FAIL: SERIAL_READ_FAILED: {}".format(error), file=sys.stderr)
                return 4

            if chunk:
                log_data.extend(chunk)
                with log_path.open("ab") as log_file:
                    log_file.write(chunk)
                    log_file.flush()

            if SELFTEST_FAIL in log_data:
                print("SMOKE_FAIL: SELFTEST_FAILED")
                return 6

            if all(marker in log_data for marker in
                   (BOOT_MARKER, SELFTEST_START, SELFTEST_OK, UACCESS_OK,
                    CREDENTIALS_OK, CONSOLE_SERVER_READY, USER_SHELL_READY,
                    SMP_BOOT_OK, BLKD_RUNNING, BKFS_READY)):
                if process.poll() is not None:
                    print("SMOKE_FAIL: QEMU_EXITED_AFTER_MARKERS (exit={})".format(
                        process.returncode
                    ))
                    return 7
                if not guest_test_sent:
                    try:
                        serial.sendall(b"test\n")
                    except OSError as error:
                        print("SMOKE_FAIL: GUEST_TEST_INPUT_FAILED: {}".format(error),
                              file=sys.stderr)
                        return 4
                    guest_test_sent = True

            if GUEST_SECURITY_FAIL in log_data:
                print("SMOKE_FAIL: GUEST_SECURITY_TEST_FAILED", file=sys.stderr)
                return 9

            if CAP_VALIDATION_FAIL in log_data:
                print("SMOKE_FAIL: CAP_VALIDATION_TEST_FAILED", file=sys.stderr)
                return 14

            if GPUD_FLUSH_FAIL in log_data:
                print("SMOKE_FAIL: GPU_FLUSH_TEST_FAILED", file=sys.stderr)
                return 15

            if DRV_CRASH_FAIL in log_data:
                print("SMOKE_FAIL: DRV_CRASH_TEST_FAILED", file=sys.stderr)
                return 16

            if SMMU_FAULT_FAIL in log_data:
                print("SMOKE_FAIL: SMMU_FAULT_TEST_FAILED", file=sys.stderr)
                return 17

            if SMP_STRESS_FAIL in log_data:
                print("SMOKE_FAIL: SMP_STRESS_FAILED (no task ran on an AP)",
                      file=sys.stderr)
                return 10

            if guest_test_sent and GUEST_SECURITY_OK in log_data \
                    and not smpstress_sent:
                try:
                    serial.sendall(b"smpstress\n")
                except OSError as error:
                    print("SMOKE_FAIL: SMP_STRESS_INPUT_FAILED: {}".format(error),
                          file=sys.stderr)
                    return 4
                smpstress_sent = True

            # The per-driver crash/reincarnation gate runs LAST, as a user
            # program, so it can never race the guest security test (which uses
            # blkd) or the SMP stress. Trigger it only after smpstress is done.
            if smpstress_sent and SMP_STRESS_OK in log_data \
                    and not drvcrash_sent:
                try:
                    serial.sendall(b"drvcrash\n")
                except OSError as error:
                    print("SMOKE_FAIL: DRV_CRASH_INPUT_FAILED: {}".format(error),
                          file=sys.stderr)
                    return 4
                drvcrash_sent = True

            # Hardware SMMU gate runs after drvcrash has reincarnated every
            # driver (so gpud is back with a fresh ring and a re-bound stream).
            if drvcrash_sent and DRV_CRASH_OK in log_data \
                    and not smmufault_sent:
                try:
                    serial.sendall(b"smmufault\n")
                except OSError as error:
                    print("SMOKE_FAIL: SMMU_FAULT_INPUT_FAILED: {}".format(error),
                          file=sys.stderr)
                    return 4
                smmufault_sent = True

            # EL0 driver pilot: the first uartd instance must have run and
            # faulted (proving kernel isolation) and the supervisor must have
            # restarted it (proving reincarnation with bounded authority). The
            # restart is asynchronous, so wait for every marker until the
            # deadline instead of sampling them once. The EL0 virtio-net driver
            # (netd) must also have started and brought the network up through
            # its shared ring (at least one ping), and the EL0 virtio-blk driver
            # (blkd) must have started and mounted BKFS through its shared ring.
            ping_ok = any(b"[net] ping #%d OK" % (i + 1) in log_data
                          for i in range(3))
            if (smpstress_sent and SMP_STRESS_OK in log_data and
                    DEVDRIVER_RUNNING in log_data and
                    DEVDRIVER_CRASHED in log_data and
                    DEVDRIVER_RESTARTED in log_data and
                    NETD_RUNNING in log_data and NETBOOT_UP in log_data and
                    ping_ok and
                    BLKD_RUNNING in log_data and BKFS_READY in log_data and
                    CAP_VALIDATION_OK in log_data and
                    INPUTD_RUNNING in log_data and
                    GPUD_RUNNING in log_data and
                    GPUD_FLUSH_OK in log_data and
                    drvcrash_sent and DRV_CRASH_OK in log_data and
                    smmufault_sent and SMMU_FAULT_OK in log_data):
                if process.poll() is not None:
                    print("SMOKE_FAIL: QEMU_EXITED_AFTER_SMP_STRESS (exit={})".format(
                        process.returncode
                    ))
                    return 7
                print("SMOKE_OK: boot, VFS proxy I/O and capability transfer, least-authority console IPC, endpoint rights and delegation, kernel selftests, credentials, user access and COW passed; SMP AP task execution confirmed; CSpace/revocation model validated at runtime (captest); EL0 driver pilot (uartd) fault-isolated and reincarnated with bounded MMIO authority; EL0 virtio-net driver (netd) running and network up through the shared ring; EL0 virtio-blk driver (blkd) running and BKFS mounted through the shared ring; EL0 virtio-input driver (inputd) running and the GUI draining its event channel; EL0 virtio-gpu driver (gpud) running and flushing the framebuffer through the shared ring; all four EL0 drivers (netd/blkd/inputd/gpud) independently fault-isolated and reincarnated with the same bounded authority (drvcrash); SMMUv3 stage-2 DMA isolation active and an out-of-window GPU DMA fault killed/reincarnated the guilty driver (smmufault)")
                return 0

            if process.poll() is not None:
                error_output = process.stderr.read().decode("utf-8", errors="replace").strip()
                print(
                    "SMOKE_FAIL: QEMU_EXITED_BEFORE_SUCCESS (exit={})".format(
                        process.returncode
                    ),
                    file=sys.stderr,
                )
                if error_output:
                    print(error_output, file=sys.stderr)
                return 4

            time.sleep(0.1)

        # Timeout: report which markers never showed up and the serial tail so a
        # boot stall, a stalled shell/VFS and a slow guest security test can be
        # told apart without re-running.
        if BOOT_MARKER not in log_data:
            result = "KERNEL_BOOT_MARKER_MISSING"
        elif SELFTEST_START not in log_data:
            result = "SELFTEST_NOT_STARTED"
        elif SELFTEST_OK not in log_data:
            result = "SELFTEST_INCOMPLETE"
        elif UACCESS_OK not in log_data:
            result = "UACCESS_SELFTEST_INCOMPLETE"
        elif CREDENTIALS_OK not in log_data:
            result = "CREDENTIAL_SELFTEST_INCOMPLETE"
        elif SMP_BOOT_OK not in log_data:
            result = "SMP_SECONDARY_CPUS_NOT_PARKED"
        elif CONSOLE_SERVER_READY not in log_data:
            result = "CONSOLE_SERVER_NOT_READY"
        elif USER_SHELL_READY not in log_data:
            result = "USER_SHELL_NOT_READY"
        elif not guest_test_sent:
            result = "GUEST_SECURITY_TEST_NOT_STARTED"
        elif GUEST_SECURITY_OK not in log_data:
            result = "GUEST_SECURITY_TEST_INCOMPLETE"
        elif not smpstress_sent:
            result = "SMP_STRESS_NOT_STARTED"
        elif SMP_STRESS_OK not in log_data:
            result = "SMP_STRESS_INCOMPLETE"
        elif not drvcrash_sent:
            result = "DRV_CRASH_NOT_STARTED"
        elif not (DEVDRIVER_RUNNING in log_data and
                  DEVDRIVER_CRASHED in log_data and
                  DEVDRIVER_RESTARTED in log_data):
            result = "EL0_DRIVER_PILOT_INCOMPLETE"
        elif not (NETD_RUNNING in log_data and NETBOOT_UP in log_data
                  and any(b"[net] ping #%d OK" % (i + 1) in log_data
                          for i in range(3))):
            result = "NETD_PILOT_INCOMPLETE"
        elif not (BLKD_RUNNING in log_data and BKFS_READY in log_data):
            result = "BLKD_PILOT_INCOMPLETE"
        elif CAP_VALIDATION_OK not in log_data:
            result = "CAP_VALIDATION_INCOMPLETE"
        elif INPUTD_RUNNING not in log_data:
            result = "INPUTD_PILOT_INCOMPLETE"
        elif GPUD_RUNNING not in log_data:
            result = "GPUD_PILOT_INCOMPLETE"
        elif GPUD_FLUSH_OK not in log_data:
            result = "GPU_FLUSH_INCOMPLETE"
        elif DRV_CRASH_OK not in log_data:
            result = "DRV_CRASH_INCOMPLETE"
        elif not smmufault_sent:
            result = "SMMU_FAULT_NOT_STARTED"
        elif SMMU_FAULT_OK not in log_data:
            result = "SMMU_FAULT_INCOMPLETE"
        else:
            result = "QEMU_DID_NOT_REMAIN_RUNNING"
        print_diagnostic(log_data)
        print("SMOKE_FAIL: {} (timeout={}s)".format(result, args.timeout), file=sys.stderr)
        return 5
    finally:
        if serial is not None:
            serial.close()
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        if process is not None and process.stderr:
            process.stderr.close()


def main():
    parser = argparse.ArgumentParser(description="Boot BrainixKernel under headless QEMU.")
    parser.add_argument("--qemu", default="qemu-system-aarch64")
    parser.add_argument("--kernel", required=True, type=Path)
    parser.add_argument("--disk", required=True, type=Path)
    parser.add_argument("--serial-log", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=120.0)
    # The CI configuration. Override with e.g. --cpu cortex-a72 to check the
    # no-PAN/no-PAC path (the paciasp/autiasp instructions are hints and run as
    # NOPs on pre-v8.3 CPUs).
    parser.add_argument("--cpu", default="max,pauth=on")
    args = parser.parse_args()

    if not args.kernel.is_file():
        print("SMOKE_FAIL: KERNEL_IMAGE_MISSING: {}".format(args.kernel), file=sys.stderr)
        return 2
    if not args.disk.is_file():
        print("SMOKE_FAIL: DISK_IMAGE_MISSING: {}".format(args.disk), file=sys.stderr)
        return 2

    socket_dir = None
    try:
        args.serial_log.parent.mkdir(parents=True, exist_ok=True)
        log_fd, log_name = tempfile.mkstemp(
            prefix="." + args.serial_log.name + ".",
            suffix=".tmp",
            dir=str(args.serial_log.parent),
        )
        os.close(log_fd)
    except OSError as error:
        print("SMOKE_FAIL: SERIAL_LOG_CREATE_FAILED: {}".format(error), file=sys.stderr)
        return 8
    log_path = Path(log_name)
    try:
        socket_dir = Path(tempfile.mkdtemp(prefix="brainix-smoke-"))
    except OSError as error:
        log_path.unlink(missing_ok=True)
        print("SMOKE_FAIL: SERIAL_SOCKET_CREATE_FAILED: {}".format(error), file=sys.stderr)
        return 8
    serial_socket_path = socket_dir / "serial.sock"

    result_code = run_smoke(args, log_path, serial_socket_path)
    try:
        # Publish the serial log and clear up the socket dir. A publish failure
        # is recorded in result_code instead of a `return` inside `finally`, so
        # it can no longer silently override the real test result.
        try:
            os.replace(log_path, args.serial_log)
        except OSError as error:
            print("SMOKE_FAIL: SERIAL_LOG_PUBLISH_FAILED: {}".format(error), file=sys.stderr)
            result_code = 8
    finally:
        if socket_dir is not None:
            shutil.rmtree(socket_dir)

    return result_code


if __name__ == "__main__":
    sys.exit(main())
