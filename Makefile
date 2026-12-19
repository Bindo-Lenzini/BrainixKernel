BUILD_DIR  := build
SRC_DIR    := src
SCRIPTS    := scripts
INITRD_DIR := initrd
MEDIA_DIR  := media
USER_DIR   := user

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_BIN := $(BUILD_DIR)/kernel.bin
MEDIA_IMG  := media.img
DISK_IMG   := disk.img
NET_PCAP   := net.pcap

CC      := clang
LD      := ld.lld
HOSTCC ?= cc
OBJCOPY ?= llvm-objcopy
QEMU    := qemu-system-aarch64
PYTHON  := python3
SMP_CPUS ?= 4
QEMU_RAM ?= 2048M
# Optional SMP scheduling trace (off by default; build with `make TRACE=1`).
TRACE ?= 0
ifeq ($(shell uname -s),Darwin)
QEMU_DISPLAY ?= cocoa,zoom-to-fit=on
else
QEMU_DISPLAY ?= gtk,zoom-to-fit=on
endif
ifeq ($(shell uname -s),Darwin)
HOST_GC_SECTIONS := -Wl,-dead_strip
else
HOST_GC_SECTIONS := -Wl,--gc-sections
endif

TARGET  := aarch64-elf

CFLAGS := --target=$(TARGET) \
          -ffreestanding -nostdlib -O2 -Wall -Wextra \
          -mgeneral-regs-only -fno-stack-protector \
          -mbranch-protection=pac-ret \
          -fno-pic -fno-pie -fno-builtin -mno-outline-atomics \
          -MMD -MP \
          -I$(SRC_DIR) -Iinclude

ASFLAGS := --target=$(TARGET)

ifneq ($(TRACE),0)
CFLAGS += -DSMP_TRACE
endif

USER_CFLAGS := --target=$(TARGET) \
               -ffreestanding -nostdlib -O2 -Wall -Wextra \
               -mgeneral-regs-only -fno-stack-protector \
               -mbranch-protection=pac-ret \
               -fno-pic -fno-pie -fno-builtin -mno-outline-atomics \
               -I$(USER_DIR) -Iinclude

QEMU_FLAGS := -M virt,gic-version=2 -cpu max,pauth=on -m $(QEMU_RAM) \
              -smp $(SMP_CPUS) \
              -device arm-smmuv3,primary-bus=pcie.0,stage=2,smmu_per_bus=off \
              -device virtio-gpu-pci,iommu_platform=on \
              -device virtio-keyboard-pci,iommu_platform=on \
              -device virtio-tablet-pci,iommu_platform=on \
              -drive id=disk0,file=$(DISK_IMG),format=raw,if=none,cache=writethrough \
              -device virtio-blk-pci,drive=disk0,disable-legacy=on,iommu_platform=on \
              -drive id=media0,file=$(MEDIA_IMG),format=raw,if=none,cache=writethrough \
              -device virtio-blk-pci,drive=media0,disable-legacy=on,iommu_platform=on \
              -netdev user,id=net0 \
              -object filter-dump,id=dump0,netdev=net0,file=$(NET_PCAP) \
              -device virtio-net-pci,netdev=net0,disable-legacy=on,iommu_platform=on \
              -serial stdio \
              -display $(QEMU_DISPLAY)

C_SOURCES := \
    $(SRC_DIR)/kernel.c \
    $(SRC_DIR)/exception.c \
    $(SRC_DIR)/mmu.c \
    $(SRC_DIR)/physmem.c \
    $(SRC_DIR)/heap.c \
    $(SRC_DIR)/dtb.c \
    $(SRC_DIR)/elf.c \
    $(SRC_DIR)/task.c \
    $(SRC_DIR)/cred.c \
    $(SRC_DIR)/cap.c \
    $(SRC_DIR)/service.c \
    $(SRC_DIR)/cpu.c \
    $(SRC_DIR)/pac.c \
    $(SRC_DIR)/sched.c \
    $(SRC_DIR)/smp.c \
    $(SRC_DIR)/signal.c \
    $(SRC_DIR)/syscall.c \
    $(SRC_DIR)/pipe.c \
    $(SRC_DIR)/ipc.c \
    $(SRC_DIR)/socket.c \
    $(SRC_DIR)/protosw.c \
    $(SRC_DIR)/in_proto.c \
    $(SRC_DIR)/vnc.c \
    $(SRC_DIR)/udp.c \
    $(SRC_DIR)/tcp.c \
    $(SRC_DIR)/virtio.c \
    $(SRC_DIR)/smmu.c \
    $(SRC_DIR)/virtio_net.c \
    $(SRC_DIR)/pci.c \
    $(SRC_DIR)/gpu.c \
    $(SRC_DIR)/vmo.c \
    $(SRC_DIR)/kms.c \
    $(SRC_DIR)/kms_display.c \
    $(SRC_DIR)/dmabuf.c \
    $(SRC_DIR)/wsi.c \
    $(SRC_DIR)/wl.c \
    $(SRC_DIR)/wl_compositor.c \
    $(SRC_DIR)/compositor.c \
    $(SRC_DIR)/fb.c \
    $(SRC_DIR)/input.c \
    $(SRC_DIR)/win.c \
    $(SRC_DIR)/initrd.c \
    $(SRC_DIR)/ksh.c \
    $(SRC_DIR)/blk.c \
    $(SRC_DIR)/bkfs.c \
    $(SRC_DIR)/editor.c \
    $(SRC_DIR)/wm.c \
    $(SRC_DIR)/icons.c \
    $(SRC_DIR)/ui.c \
    $(SRC_DIR)/sysmon.c \
    $(SRC_DIR)/vault_ui.c \
    $(SRC_DIR)/files.c \
    $(SRC_DIR)/startmenu.c \
    $(SRC_DIR)/rtc.c \
    $(SRC_DIR)/wallpaper.c \
    $(SRC_DIR)/desktop.c \
    $(SRC_DIR)/inflate.c \
    $(SRC_DIR)/png.c \
    $(SRC_DIR)/jpeg.c \
    $(SRC_DIR)/media.c \
    $(SRC_DIR)/personalize.c \
    $(SRC_DIR)/clipboard.c \
    $(SRC_DIR)/about.c \
    $(SRC_DIR)/backdrop.c \
    $(SRC_DIR)/ttf.c \
    $(SRC_DIR)/ipv4.c \
    $(SRC_DIR)/net.c \
    $(SRC_DIR)/arp.c \
    $(SRC_DIR)/dhcp.c \
    $(SRC_DIR)/sha256.c \
    $(SRC_DIR)/sha256_selftest.c \
    $(SRC_DIR)/cryptovault.c \
    $(SRC_DIR)/sysinfo.c \
    $(SRC_DIR)/sbuf.c \
    $(SRC_DIR)/ipc_ring.c \
    $(SRC_DIR)/random.c \
    $(SRC_DIR)/icmp.c

GEN_C := \
    $(BUILD_DIR)/font8x16_aa.c \
    $(BUILD_DIR)/font8x14_aa.c \
    $(BUILD_DIR)/initrd_data.c \
    $(BUILD_DIR)/font_jbm.c \
    $(BUILD_DIR)/font_inter.c \
    $(BUILD_DIR)/font_cantarell.c

ASM_OBJS := \
    $(BUILD_DIR)/_start.o \
    $(BUILD_DIR)/pauth.o \
    $(BUILD_DIR)/uaccess.o \
    $(BUILD_DIR)/user_demo.o \
    $(BUILD_DIR)/fp.o

C_OBJS   := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(C_SOURCES))
GEN_OBJS := $(patsubst $(BUILD_DIR)/%.c,$(BUILD_DIR)/%.o,$(GEN_C))

ALL_OBJS := $(ASM_OBJS) $(C_OBJS) $(GEN_OBJS)

USER_OBJS_BASE := \
    $(BUILD_DIR)/user/crt0.o \
    $(BUILD_DIR)/user/syscall.o \
    $(BUILD_DIR)/user/libc.o \
    $(BUILD_DIR)/user/dns.o \
    $(BUILD_DIR)/user/io.o \
    $(BUILD_DIR)/user/vfs_client.o \
    $(BUILD_DIR)/user/posix.o

USER_PROGS := test sh console vfsd echo hello wc ls cat whoami udp_send udp_echo host tcp_connect wget sbufdemo ringdemo smpstress uartd netd blkd inputd gpud compositord captest drvcrash smmufault kill

.PHONY: all clean run smoke host-test sched-stress ipc-wake-stress ipc-wake-fuzz \
        smp-wake-race ipc-ring-stress ipc-ring-fuzz smp-wake-fuzz cap-cspace-stress cap-cspace-fuzz \
        cap-resource-stress cap-resource-fuzz svc-reincarnate-stress \
        svc-reincarnate-fuzz cap-descriptor-stress cap-descriptor-fuzz \
        crypto-vault-stress crypto-vault-fuzz

all: $(KERNEL_BIN)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/user:
	@mkdir -p $(BUILD_DIR)/user

$(BUILD_DIR)/user/crt0.o: $(USER_DIR)/crt0.S | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/syscall.o: $(USER_DIR)/syscall.S | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/libc.o: $(USER_DIR)/libc.c $(USER_DIR)/libc.h $(USER_DIR)/user.h include/posix_abi.h | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/dns.o: $(USER_DIR)/dns.c $(USER_DIR)/dns.h $(USER_DIR)/user.h $(USER_DIR)/libc.h | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/vfs_client.o: $(USER_DIR)/vfs_client.c $(USER_DIR)/vfs.h $(USER_DIR)/user.h $(USER_DIR)/libc.h include/vfs_protocol.h include/posix_abi.h | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/io.o: $(USER_DIR)/io.c $(USER_DIR)/vfs.h $(USER_DIR)/user.h $(USER_DIR)/libc.h include/vfs_protocol.h include/posix_abi.h | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/posix.o: $(USER_DIR)/posix.c $(USER_DIR)/user.h $(USER_DIR)/libc.h $(USER_DIR)/vfs.h include/vfs_protocol.h include/posix_abi.h | $(BUILD_DIR)/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

define build_user_prog
$(BUILD_DIR)/user/$(1).o: $(USER_DIR)/$(1).c $(USER_DIR)/user.h $(USER_DIR)/libc.h $(USER_DIR)/vfs.h include/vfs_protocol.h include/gpud_proto.h include/kms_proto.h include/kms.h include/ipc_ring_proto.h include/posix_abi.h include/bkos.h include/brainix_abi.h | $(BUILD_DIR)/user
	$$(CC) $$(USER_CFLAGS) -c $$< -o $$@

$(BUILD_DIR)/user/$(1).elf: $(USER_OBJS_BASE) $(BUILD_DIR)/user/$(1).o $(USER_DIR)/linker.ld
	$$(LD) -s -z max-page-size=0x1000 -T $(USER_DIR)/linker.ld -o $$@ \
	    $(USER_OBJS_BASE) $(BUILD_DIR)/user/$(1).o

$(INITRD_DIR)/$(1).elf: $(BUILD_DIR)/user/$(1).elf
	cp $$< $$@
endef

$(foreach p,$(USER_PROGS),$(eval $(call build_user_prog,$(p))))

$(BUILD_DIR)/font8x16_aa.c: $(SCRIPTS)/mkfont.py | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkfont.py $@ --name font8x16_aa \
	    --header font8x16_aa.h --cell-h 32 --size 24 --baseline 24

$(BUILD_DIR)/font8x14_aa.c: $(SCRIPTS)/mkfont.py | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkfont.py $@ --name font8x14_aa \
	    --header font8x14_aa.h --cell-h 28 --size 21 --baseline 21

$(BUILD_DIR)/font_jbm.c: fonts/JetBrainsMono-Regular.ttf $(SCRIPTS)/mkttf.py | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkttf.py $@ jbm fonts/JetBrainsMono-Regular.ttf

$(BUILD_DIR)/font_inter.c: fonts/Inter-Regular.ttf $(SCRIPTS)/mkttf.py | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkttf.py $@ inter fonts/Inter-Regular.ttf

$(BUILD_DIR)/font_cantarell.c: fonts/Cantarell-Regular.otf $(SCRIPTS)/mkttf.py | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkttf.py $@ cantarell fonts/Cantarell-Regular.otf

INITRD_ELFS := $(foreach p,$(USER_PROGS),$(INITRD_DIR)/$(p).elf)

$(BUILD_DIR)/initrd_data.c: $(SCRIPTS)/mkinitrd.py $(INITRD_ELFS) $(wildcard $(INITRD_DIR)/*) | $(BUILD_DIR)
	$(PYTHON) $(SCRIPTS)/mkinitrd.py $(INITRD_DIR) $@

$(MEDIA_IMG): $(SCRIPTS)/mkmedia.py $(wildcard $(MEDIA_DIR)/*)
	$(PYTHON) $(SCRIPTS)/mkmedia.py $(MEDIA_DIR) $@

$(DISK_IMG):
	@echo "[disk] creating empty $@ (16 MB)"
	@dd if=/dev/zero of=$@ bs=1M count=16 2>/dev/null
	@echo "[disk] done"

# fb.c is the only kernel TU that uses ARM NEON (SIMD) for pixel fill/copy.
# It is compiled without -mgeneral-regs-only (FP registers available) and with
# auto-vectorization disabled so only the explicit intrinsics use FP — keeping
# the FP usage predictable and confined to task-context pixel primitives.
SIMD_CFLAGS := $(filter-out -mgeneral-regs-only,$(CFLAGS)) \
               -fno-vectorize -fno-slp-vectorize
$(BUILD_DIR)/fb.o: $(SRC_DIR)/fb.c $(SRC_DIR)/fb.h $(SRC_DIR)/gpu.h \
                   $(SRC_DIR)/font8x16_aa.h $(SRC_DIR)/font8x14_aa.h | $(BUILD_DIR)
	$(CC) $(SIMD_CFLAGS) -c $< -o $@

# ttf.c compiles stb_truetype, which uses float math (FP registers) — it is
# built like fb.c, without -mgeneral-regs-only. FP use is confined to GUI task
# context (CPACR_EL1.FPEN enabled; FP state saved at context switch).
$(BUILD_DIR)/ttf.o: $(SRC_DIR)/ttf.c $(SRC_DIR)/ttf.h $(SRC_DIR)/stb_truetype.h \
                    $(SRC_DIR)/fb.h | $(BUILD_DIR)
	$(CC) $(SIMD_CFLAGS) -Wno-unused-parameter -c $< -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(BUILD_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.s | $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.S | $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(KERNEL_ELF): $(ALL_OBJS) linker.ld
	$(LD) -T linker.ld -o $@ $(ALL_OBJS)

$(KERNEL_BIN): $(KERNEL_ELF)
	$(OBJCOPY) -O binary $< $@

run: $(KERNEL_BIN) $(MEDIA_IMG) $(DISK_IMG) $(INITRD_ELFS)
	$(QEMU) $(QEMU_FLAGS) -kernel $(KERNEL_BIN)

smoke: $(KERNEL_BIN) $(DISK_IMG)
	sh $(SCRIPTS)/smoke.sh --qemu "$(QEMU)" --kernel "$(KERNEL_BIN)" \
	    --disk "$(DISK_IMG)" --serial-log "$(BUILD_DIR)/smoke-serial.log"

$(BUILD_DIR)/elf_test: tests/elf_test.c $(SRC_DIR)/elf.c $(SRC_DIR)/elf.h \
                       $(SRC_DIR)/cpu.c $(SRC_DIR)/cpu.h \
                       $(SRC_DIR)/smp_defs.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DCPU_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/elf_test.c $(SRC_DIR)/elf.c $(SRC_DIR)/cpu.c -o $@

$(BUILD_DIR)/bkfs_test: tests/bkfs_test.c $(SRC_DIR)/bkfs.c $(SRC_DIR)/cred.c \
                        $(SRC_DIR)/bkfs.h $(SRC_DIR)/blk.h $(SRC_DIR)/cred.h \
                        $(SRC_DIR)/spinlock.h include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread -iquote $(SRC_DIR) -Iinclude \
	    tests/bkfs_test.c $(SRC_DIR)/bkfs.c $(SRC_DIR)/cred.c -o $@

$(BUILD_DIR)/task_refcount_test: tests/task_refcount_test.c \
                                 $(SRC_DIR)/task.h include/cap.h \
                                 include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread -iquote $(SRC_DIR) -Iinclude \
	    tests/task_refcount_test.c -o $@

$(BUILD_DIR)/sched_test: tests/sched_test.c $(SRC_DIR)/sched.c \
                         $(SRC_DIR)/sched.h $(SRC_DIR)/task.h $(SRC_DIR)/mmu.h \
                         $(SRC_DIR)/smp.h $(SRC_DIR)/smp_defs.h \
                         $(SRC_DIR)/cpu.c $(SRC_DIR)/cpu.h \
                         $(SRC_DIR)/spinlock.h \
                         include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread \
	    -DSCHED_HOST_TEST -DCPU_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/sched_test.c $(SRC_DIR)/sched.c $(SRC_DIR)/cpu.c -o $@

# Multicore scheduler stress + fuzz harness (ASan/UBSan). Standalone mode
# hammers yield/wake/block/remove from several CPU threads and checks run-queue
# and ownership invariants; built with -DSTANDALONE and run by `make sched-stress`.
$(BUILD_DIR)/sched_stress: tests/sched_stress.c $(SRC_DIR)/sched.c \
                           $(SRC_DIR)/sched.h $(SRC_DIR)/task.h $(SRC_DIR)/mmu.h \
                           $(SRC_DIR)/smp.h $(SRC_DIR)/smp_defs.h \
                           $(SRC_DIR)/cpu.c $(SRC_DIR)/cpu.h \
                           $(SRC_DIR)/spinlock.h \
                           include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -DSCHED_HOST_TEST -DCPU_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/sched_stress.c $(SRC_DIR)/sched.c $(SRC_DIR)/cpu.c -o $@

# Cross-CPU wake/block/IPI race harness. Standalone mode runs deterministic
# regressions (deferred reschedule delivers a woken task to the right CPU;
# generation rewind across CPUs) plus a concurrent stress; built with
# -DSTANDALONE and run by `make smp-wake-race`. The default libFuzzer target
# randomizes SVC enter/exit, yield, block and wake across 4 CPUs and checks the
# scheduler invariants after every step; run by `make smp-wake-fuzz`.
$(BUILD_DIR)/smp_wake_race: tests/smp_wake_race.c $(SRC_DIR)/sched.c \
                            $(SRC_DIR)/sched.h $(SRC_DIR)/task.h $(SRC_DIR)/mmu.h \
                            $(SRC_DIR)/smp.h $(SRC_DIR)/smp_defs.h \
                            $(SRC_DIR)/cpu.c $(SRC_DIR)/cpu.h \
                            $(SRC_DIR)/spinlock.h \
                            include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -DSCHED_HOST_TEST -DCPU_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/smp_wake_race.c $(SRC_DIR)/sched.c $(SRC_DIR)/cpu.c -o $@

$(BUILD_DIR)/smp_wake_race_libfuzzer: tests/smp_wake_race.c $(SRC_DIR)/sched.c \
                            $(SRC_DIR)/sched.h $(SRC_DIR)/task.h $(SRC_DIR)/mmu.h \
                            $(SRC_DIR)/smp.h $(SRC_DIR)/smp_defs.h \
                            $(SRC_DIR)/cpu.c $(SRC_DIR)/cpu.h \
                            $(SRC_DIR)/spinlock.h \
                            include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -DSCHED_HOST_TEST -DCPU_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/smp_wake_race.c $(SRC_DIR)/sched.c $(SRC_DIR)/cpu.c -o $@

$(BUILD_DIR)/mmu_cow_test: tests/mmu_cow_test.c $(SRC_DIR)/mmu.c \
                           $(SRC_DIR)/mmu.h $(SRC_DIR)/physmem.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread -DMMU_HOST_TEST \
	    -ffunction-sections -fdata-sections -iquote $(SRC_DIR) \
	    tests/mmu_cow_test.c $(SRC_DIR)/mmu.c \
	    $(HOST_GC_SECTIONS) -o $@

$(BUILD_DIR)/ipc_test: tests/ipc_test.c $(SRC_DIR)/ipc.c $(SRC_DIR)/ipc.h \
                       $(SRC_DIR)/spinlock.h include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread -iquote $(SRC_DIR) -Iinclude \
	    tests/ipc_test.c $(SRC_DIR)/ipc.c -o $@

$(BUILD_DIR)/tcp_recv_test: tests/tcp_recv_test.c $(SRC_DIR)/tcp.c \
                            $(SRC_DIR)/tcp.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/tcp_recv_test.c $(SRC_DIR)/tcp.c -o $@

$(BUILD_DIR)/pipe_recv_test: tests/pipe_recv_test.c $(SRC_DIR)/pipe.c \
                             $(SRC_DIR)/pipe.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/pipe_recv_test.c $(SRC_DIR)/pipe.c -o $@

$(BUILD_DIR)/socket_rx_test: tests/socket_rx_test.c $(SRC_DIR)/socket.c \
                             $(SRC_DIR)/socket.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/socket_rx_test.c $(SRC_DIR)/socket.c -o $@

$(BUILD_DIR)/physmem_test: tests/physmem_test.c $(SRC_DIR)/physmem.c \
                           $(SRC_DIR)/physmem.h $(SRC_DIR)/dtb.h \
                           $(SRC_DIR)/mmu.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pthread -iquote $(SRC_DIR) -Iinclude \
	    tests/physmem_test.c $(SRC_DIR)/physmem.c -o $@

$(BUILD_DIR)/heap_test: tests/heap_test.c $(SRC_DIR)/heap.c \
                        $(SRC_DIR)/heap.h $(SRC_DIR)/physmem.h \
                        include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/heap_test.c $(SRC_DIR)/heap.c -o $@

$(BUILD_DIR)/net_input_test: tests/net_input_test.c $(SRC_DIR)/ipv4.c \
                             $(SRC_DIR)/icmp.c $(SRC_DIR)/udp.c \
                             $(SRC_DIR)/tcp.c $(SRC_DIR)/virtio_net.h \
                             $(SRC_DIR)/socket.c | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -ffunction-sections -fdata-sections -iquote $(SRC_DIR) -Iinclude \
	    tests/net_input_test.c $(SRC_DIR)/ipv4.c $(SRC_DIR)/icmp.c \
	    $(SRC_DIR)/udp.c \
	    $(SRC_DIR)/tcp.c $(SRC_DIR)/socket.c $(HOST_GC_SECTIONS) -o $@

$(BUILD_DIR)/virtio_blk_test: tests/virtio_blk_test.c \
                              $(SRC_DIR)/virtio_blk.h \
                              $(SRC_DIR)/virtio.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/virtio_blk_test.c -o $@

$(BUILD_DIR)/virtio_gpu_test: tests/virtio_gpu_test.c \
                              $(SRC_DIR)/gpu.h $(SRC_DIR)/virtio.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -iquote $(SRC_DIR) -Iinclude \
	    tests/virtio_gpu_test.c -o $@

$(BUILD_DIR)/fb_test: tests/fb_test.c $(SRC_DIR)/fb.c $(SRC_DIR)/fb.h \
                      $(BUILD_DIR)/font8x16_aa.c $(BUILD_DIR)/font8x14_aa.c \
                      $(SRC_DIR)/gpu.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DFB_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/fb_test.c $(SRC_DIR)/fb.c $(BUILD_DIR)/font8x16_aa.c \
	    $(BUILD_DIR)/font8x14_aa.c -o $@ -lm

$(BUILD_DIR)/ttf_test: tests/ttf_test.c $(SRC_DIR)/ttf.c $(SRC_DIR)/ttf.h \
                        $(SRC_DIR)/stb_truetype.h \
                        $(BUILD_DIR)/font_jbm.c $(BUILD_DIR)/font_inter.c \
                        $(BUILD_DIR)/font_cantarell.c | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/ttf_test.c $(SRC_DIR)/ttf.c $(BUILD_DIR)/font_jbm.c \
	    $(BUILD_DIR)/font_inter.c $(BUILD_DIR)/font_cantarell.c -o $@ -lm

$(BUILD_DIR)/input_priority_test: tests/input_priority_test.c | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror \
	    tests/input_priority_test.c -o $@

$(BUILD_DIR)/kms_test: tests/kms_test.c $(SRC_DIR)/kms.c $(SRC_DIR)/dmabuf.c \
                        include/kms.h include/dmabuf.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DKMS_HOST_TEST -DDMABUF_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/kms_test.c $(SRC_DIR)/kms.c $(SRC_DIR)/dmabuf.c -o $@

$(BUILD_DIR)/kms_display_test: tests/kms_display_test.c $(SRC_DIR)/kms.c \
                               $(SRC_DIR)/kms_display.c $(SRC_DIR)/dmabuf.c \
                               include/kms.h include/dmabuf.h \
                               include/kms_display.h include/kms_proto.h \
                               | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DKMS_HOST_TEST \
	    -DDMABUF_HOST_TEST -iquote $(SRC_DIR) -Iinclude \
	    tests/kms_display_test.c $(SRC_DIR)/kms.c $(SRC_DIR)/kms_display.c \
	    $(SRC_DIR)/dmabuf.c -o $@

$(BUILD_DIR)/dmabuf_test: tests/dmabuf_test.c $(SRC_DIR)/dmabuf.c \
                          $(SRC_DIR)/kms.c include/dmabuf.h include/kms.h \
                          | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DDMABUF_HOST_TEST -DKMS_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/dmabuf_test.c $(SRC_DIR)/dmabuf.c $(SRC_DIR)/kms.c -o $@

$(BUILD_DIR)/wsi_test: tests/wsi_test.c $(SRC_DIR)/wsi.c $(SRC_DIR)/dmabuf.c \
                       $(SRC_DIR)/kms.c $(SRC_DIR)/kms_display.c \
                       include/wsi.h include/dmabuf.h include/kms.h \
                       include/kms_display.h include/kms_proto.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DWSI_HOST_TEST -DKMS_HOST_TEST \
	    -DDMABUF_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/wsi_test.c $(SRC_DIR)/wsi.c $(SRC_DIR)/dmabuf.c $(SRC_DIR)/kms.c \
	    $(SRC_DIR)/kms_display.c -o $@

$(BUILD_DIR)/wl_test: tests/wl_test.c $(SRC_DIR)/wl.c include/wl.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DWL_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/wl_test.c $(SRC_DIR)/wl.c -o $@

$(BUILD_DIR)/wl_compositor_test: tests/wl_compositor_test.c $(SRC_DIR)/wl.c \
                                 $(SRC_DIR)/wl_compositor.c include/wl.h \
                                 include/wl_compositor.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DWL_HOST_TEST \
	    -DWL_COMPOSITOR_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/wl_compositor_test.c $(SRC_DIR)/wl.c $(SRC_DIR)/wl_compositor.c \
	    -o $@

$(BUILD_DIR)/compositor_test: tests/compositor_test.c $(SRC_DIR)/compositor.c \
                               $(SRC_DIR)/wl.c $(SRC_DIR)/wl_compositor.c \
                               $(SRC_DIR)/dmabuf.c $(SRC_DIR)/wsi.c \
                               $(SRC_DIR)/kms.c $(SRC_DIR)/kms_display.c \
                               include/compositor.h include/wl.h \
                               include/wl_compositor.h include/dmabuf.h \
                               include/wsi.h include/kms.h \
                               include/kms_display.h include/kms_proto.h \
                               | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -DCOMPOSITOR_HOST_TEST \
	    -DWL_HOST_TEST -DWL_COMPOSITOR_HOST_TEST -DWSI_HOST_TEST \
	    -DDMABUF_HOST_TEST -DKMS_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/compositor_test.c $(SRC_DIR)/compositor.c $(SRC_DIR)/wl.c \
	    $(SRC_DIR)/wl_compositor.c $(SRC_DIR)/dmabuf.c $(SRC_DIR)/wsi.c \
	    $(SRC_DIR)/kms.c $(SRC_DIR)/kms_display.c -o $@

$(BUILD_DIR)/image_decode_fuzz: tests/image_decode_fuzz.c $(SRC_DIR)/png.c \
                                $(SRC_DIR)/png.h $(SRC_DIR)/inflate.c \
                                $(SRC_DIR)/inflate.h $(SRC_DIR)/jpeg.c \
                                $(SRC_DIR)/jpeg.h $(SRC_DIR)/physmem.h \
                                | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/image_decode_fuzz.c $(SRC_DIR)/png.c $(SRC_DIR)/inflate.c \
	    $(SRC_DIR)/jpeg.c -o $@

-include $(C_OBJS:.o=.d) $(GEN_OBJS:.o=.d)

host-test: $(BUILD_DIR)/elf_test $(BUILD_DIR)/bkfs_test $(BUILD_DIR)/sched_test \
           $(BUILD_DIR)/task_refcount_test \
           $(BUILD_DIR)/mmu_cow_test $(BUILD_DIR)/ipc_test \
           $(BUILD_DIR)/tcp_recv_test $(BUILD_DIR)/pipe_recv_test \
           $(BUILD_DIR)/socket_rx_test $(BUILD_DIR)/physmem_test \
           $(BUILD_DIR)/heap_test \
           $(BUILD_DIR)/net_input_test $(BUILD_DIR)/virtio_blk_test \
           $(BUILD_DIR)/virtio_gpu_test $(BUILD_DIR)/cap_cspace_test \
           $(BUILD_DIR)/cap_resource_test $(BUILD_DIR)/svc_reincarnate_test \
           $(BUILD_DIR)/cap_descriptor_test \
           $(BUILD_DIR)/cryptovault_test \
           $(BUILD_DIR)/sbuf_test $(BUILD_DIR)/ipc_ring_test \
           $(BUILD_DIR)/posix_abi_test \
           $(BUILD_DIR)/fb_test \
           $(BUILD_DIR)/ttf_test \
           $(BUILD_DIR)/input_priority_test \
           $(BUILD_DIR)/kms_test \
           $(BUILD_DIR)/kms_display_test \
           $(BUILD_DIR)/dmabuf_test \
           $(BUILD_DIR)/wsi_test \
           $(BUILD_DIR)/wl_test \
           $(BUILD_DIR)/wl_compositor_test \
           $(BUILD_DIR)/compositor_test \
           $(BUILD_DIR)/image_decode_fuzz
	$(BUILD_DIR)/elf_test
	$(BUILD_DIR)/bkfs_test
	$(BUILD_DIR)/sched_test
	$(BUILD_DIR)/task_refcount_test
	$(BUILD_DIR)/mmu_cow_test
	$(BUILD_DIR)/ipc_test
	$(BUILD_DIR)/tcp_recv_test
	$(BUILD_DIR)/pipe_recv_test
	$(BUILD_DIR)/socket_rx_test
	$(BUILD_DIR)/physmem_test
	$(BUILD_DIR)/heap_test
	$(BUILD_DIR)/net_input_test
	$(BUILD_DIR)/virtio_blk_test
	$(BUILD_DIR)/virtio_gpu_test
	$(BUILD_DIR)/cap_cspace_test
	$(BUILD_DIR)/cap_resource_test
	$(BUILD_DIR)/svc_reincarnate_test
	$(BUILD_DIR)/cap_descriptor_test
	$(BUILD_DIR)/cryptovault_test
	$(BUILD_DIR)/sbuf_test
	$(BUILD_DIR)/ipc_ring_test
	$(BUILD_DIR)/posix_abi_test
	$(BUILD_DIR)/fb_test
	$(BUILD_DIR)/ttf_test
	$(BUILD_DIR)/input_priority_test
	$(BUILD_DIR)/kms_test
	$(BUILD_DIR)/kms_display_test
	$(BUILD_DIR)/dmabuf_test
	$(BUILD_DIR)/wsi_test
	$(BUILD_DIR)/wl_test
	$(BUILD_DIR)/wl_compositor_test
	$(BUILD_DIR)/compositor_test
	$(BUILD_DIR)/image_decode_fuzz

sched-stress: $(BUILD_DIR)/sched_stress
	$(BUILD_DIR)/sched_stress

smp-wake-race: $(BUILD_DIR)/smp_wake_race
	$(BUILD_DIR)/smp_wake_race

smp-wake-fuzz: $(BUILD_DIR)/smp_wake_race_libfuzzer
	$(BUILD_DIR)/smp_wake_race_libfuzzer -runs=5000000 -timeout=30 -max_len=64

# Capability-space harness (src/cap.c + include/cap.h). Standalone mode runs
# deterministic regressions (attenuation, revocation cascade, delete-with-
# reparent, generation/use-after-revoke safety, fork-copy independence, bounds
# and no-privilege-escalation) plus a multi-threaded concurrent stress, built
# with -DSTANDALONE and run by `make cap-cspace-stress`. The default libFuzzer
# target drives a single-threaded mint/derive/revoke/delete/lookup/copy state
# machine and validates the CSpace invariants plus a snapshot oracle after
# every step (ASan/UBSan) and is run by `make cap-cspace-fuzz`.
$(BUILD_DIR)/cap_cspace_test: tests/cap_cspace_test.c $(SRC_DIR)/cap.c \
                              include/cap.h include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_cspace_test.c $(SRC_DIR)/cap.c -o $@

$(BUILD_DIR)/cap_cspace_test_libfuzzer: tests/cap_cspace_test.c $(SRC_DIR)/cap.c \
                              include/cap.h include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_cspace_test.c $(SRC_DIR)/cap.c -o $@

cap-cspace-stress: $(BUILD_DIR)/cap_cspace_test
	$(BUILD_DIR)/cap_cspace_test

cap-cspace-fuzz: $(BUILD_DIR)/cap_cspace_test_libfuzzer
	$(BUILD_DIR)/cap_cspace_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Device-resource (MMIO/DMA) capability-gate harness (src/cap.c:
# cap_resource_access). Standalone mode runs deterministic regressions for
# in-range/boundary access, out-of-range and missing-right denial, dead/stale
# and wrong-type caps, overflow (offset+len and base+offset wrap), derivation
# attenuation, plus a multi-threaded concurrent stress. The default libFuzzer
# target churns resource capabilities and compares every access against an
# independent reference model (ASan/UBSan).
$(BUILD_DIR)/cap_resource_test: tests/cap_resource_test.c $(SRC_DIR)/cap.c \
                                include/cap.h include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_resource_test.c $(SRC_DIR)/cap.c -o $@

$(BUILD_DIR)/cap_resource_test_libfuzzer: tests/cap_resource_test.c $(SRC_DIR)/cap.c \
                                include/cap.h include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_resource_test.c $(SRC_DIR)/cap.c -o $@

cap-resource-stress: $(BUILD_DIR)/cap_resource_test
	$(BUILD_DIR)/cap_resource_test

cap-resource-fuzz: $(BUILD_DIR)/cap_resource_test_libfuzzer
	$(BUILD_DIR)/cap_resource_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Service reincarnation harness (src/service.c + src/cap.c: cap_mint_template /
# cap_revoke_all). Standalone mode runs deterministic regressions for template
# minting (exact authority, atomic rollback on invalid entry / slot exhaustion),
# cascade revocation (empty CSpace, stale handles), the bounded-authority
# restart invariant (old authority revoked, new authority never escalated),
# stale/duplicate death reports, the restart budget (no livelock), and a
# multi-threaded concurrent stress (claim atomicity + gate access under revoke);
# built with -DSTANDALONE and run by `make svc-reincarnate-stress`. The default
# libFuzzer target churns a service instance and CSpaces and checks the
# bounded-authority invariant and restart budget after every step (ASan/UBSan)
# and is run by `make svc-reincarnate-fuzz`.
$(BUILD_DIR)/svc_reincarnate_test: tests/svc_reincarnate_test.c \
                                $(SRC_DIR)/service.c $(SRC_DIR)/cap.c \
                                $(SRC_DIR)/cryptovault.c $(SRC_DIR)/sha256.c \
                                $(SRC_DIR)/sbuf.c $(SRC_DIR)/ipc_ring.c \
                                include/service.h include/cap.h \
                                include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -DSERVICE_HOST_TEST -DSBUF_HOST_TEST -DMMU_HOST_TEST \
	    -DIPC_RING_HOST_TEST \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/svc_reincarnate_test.c $(SRC_DIR)/service.c $(SRC_DIR)/cap.c \
	    $(SRC_DIR)/cryptovault.c $(SRC_DIR)/sha256.c $(SRC_DIR)/sbuf.c \
	    $(SRC_DIR)/ipc_ring.c -o $@

$(BUILD_DIR)/svc_reincarnate_test_libfuzzer: tests/svc_reincarnate_test.c \
                                $(SRC_DIR)/service.c $(SRC_DIR)/cap.c \
                                $(SRC_DIR)/cryptovault.c $(SRC_DIR)/sha256.c \
                                $(SRC_DIR)/sbuf.c $(SRC_DIR)/ipc_ring.c \
                                include/service.h include/cap.h \
                                include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -DSERVICE_HOST_TEST -DSBUF_HOST_TEST -DMMU_HOST_TEST \
	    -DIPC_RING_HOST_TEST \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/svc_reincarnate_test.c $(SRC_DIR)/service.c $(SRC_DIR)/cap.c \
	    $(SRC_DIR)/cryptovault.c $(SRC_DIR)/sha256.c $(SRC_DIR)/sbuf.c \
	    $(SRC_DIR)/ipc_ring.c -o $@

svc-reincarnate-stress: $(BUILD_DIR)/svc_reincarnate_test
	$(BUILD_DIR)/svc_reincarnate_test

svc-reincarnate-fuzz: $(BUILD_DIR)/svc_reincarnate_test_libfuzzer
	$(BUILD_DIR)/svc_reincarnate_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Descriptor-capability harness (src/cap.c: cap_mint_descriptor /
# cap_descriptor_authorized / cap_revoke_descriptors). Standalone mode runs
# deterministic regressions for mint validation (type/rights/resource), the
# authorization gate (right/type/resource/stale-generation/dead-slot/out-of-
# range), cascade revoke by resource, whole-CSpace revoke (service teardown),
# the leaf property of descriptor tokens (no DERIVE, no subtree to cascade),
# and a multi-threaded concurrent stress; built with -DSTANDALONE and run by
# `make cap-descriptor-stress`. The default libFuzzer target churns descriptor
# tokens and compares the gate against an independent reference model built
# from cap_lookup (ASan/UBSan) and is run by `make cap-descriptor-fuzz`.
$(BUILD_DIR)/cap_descriptor_test: tests/cap_descriptor_test.c $(SRC_DIR)/cap.c \
                                include/cap.h include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_descriptor_test.c $(SRC_DIR)/cap.c -o $@

$(BUILD_DIR)/cap_descriptor_test_libfuzzer: tests/cap_descriptor_test.c \
                                $(SRC_DIR)/cap.c include/cap.h \
                                include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude \
	    tests/cap_descriptor_test.c $(SRC_DIR)/cap.c -o $@

cap-descriptor-stress: $(BUILD_DIR)/cap_descriptor_test
	$(BUILD_DIR)/cap_descriptor_test

cap-descriptor-fuzz: $(BUILD_DIR)/cap_descriptor_test_libfuzzer
	$(BUILD_DIR)/cap_descriptor_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Crypto Vault harness (src/cryptovault.c). Standalone mode runs deterministic
# regressions for ChaCha20 (RFC 8439) and HMAC-SHA256 (RFC 4231) vectors,
# MAC/verify and encrypt/decrypt round-trips, right gating (missing WRITE /
# REVOKE), stale handles after revoke+reuse, cross-CSpace isolation (a forked
# copy of the capability cannot use or wipe the original key), the whole-CSpace
# purge cascade (service death / restart), bounds/overflow rejection, vault-full
# behaviour, and a multi-threaded concurrent stress cross-checked against an
# independent reference model; built with -DSTANDALONE and run by
# `make crypto-vault-stress`. The default libFuzzer target churns keys across
# two CSpaces and compares every vault output against the independent reference
# model (ASan/UBSan) and is run by `make crypto-vault-fuzz`.
$(BUILD_DIR)/cryptovault_test: tests/cryptovault_test.c $(SRC_DIR)/cryptovault.c \
                                $(SRC_DIR)/cap.c $(SRC_DIR)/sha256.c \
                                src/cryptovault.h include/cap.h include/spinlock.h \
                                src/sha256.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/cryptovault_test.c $(SRC_DIR)/cryptovault.c $(SRC_DIR)/cap.c \
	    $(SRC_DIR)/sha256.c -o $@

$(BUILD_DIR)/cryptovault_test_libfuzzer: tests/cryptovault_test.c \
                                $(SRC_DIR)/cryptovault.c $(SRC_DIR)/cap.c \
                                $(SRC_DIR)/sha256.c src/cryptovault.h \
                                include/cap.h include/spinlock.h src/sha256.h \
                                | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/cryptovault_test.c $(SRC_DIR)/cryptovault.c $(SRC_DIR)/cap.c \
	    $(SRC_DIR)/sha256.c -o $@

crypto-vault-stress: $(BUILD_DIR)/cryptovault_test
	$(BUILD_DIR)/cryptovault_test

crypto-vault-fuzz: $(BUILD_DIR)/cryptovault_test_libfuzzer
	$(BUILD_DIR)/cryptovault_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Shared zero-copy buffer harness (src/sbuf.c + src/cap.c). Standalone mode runs
# deterministic regressions for the CAP_TYPE_SBUF gate (bounds/overflow/rights/
# type), the ref-counted buffer lifetime (free only at the last reference), the
# revoke/teardown hooks (destroy / purge-slot / purge-cspace unmap every mapping
# and drop refs so no mapped buffer outlives its owner), the no-derive property
# of an SBUF capability, cross-CSpace owner isolation, and a multi-threaded
# concurrent create/map/unmap/destroy stress; built with -DSBUF_HOST_TEST
# -DMMU_HOST_TEST -DSTANDALONE and run by `make sbuf-stress`.
# POSIX/musl ABI header harness (include/posix_abi.h). Validates the
# Linux/musl AArch64-compatible ABI layout (errno, struct stat, utsname,
# timespec), clock/seek/getrandom constants, and the pure seek/timespec/stat
# conversion helpers shared by the kernel and the user runtime.
$(BUILD_DIR)/posix_abi_test: tests/posix_abi_test.c include/posix_abi.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -fsanitize=address,undefined \
	    -fno-omit-frame-pointer -Iinclude tests/posix_abi_test.c -o $@

posix-abi-test: $(BUILD_DIR)/posix_abi_test
	$(BUILD_DIR)/posix_abi_test

$(BUILD_DIR)/sbuf_test: tests/sbuf_test.c $(SRC_DIR)/sbuf.c $(SRC_DIR)/cap.c \
                        src/sbuf.h include/cap.h include/spinlock.h \
                        src/mmu.h src/physmem.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -DSBUF_HOST_TEST -DMMU_HOST_TEST \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/sbuf_test.c $(SRC_DIR)/sbuf.c $(SRC_DIR)/cap.c -o $@

sbuf-stress: $(BUILD_DIR)/sbuf_test
	$(BUILD_DIR)/sbuf_test

$(BUILD_DIR)/sbuf_test_libfuzzer: tests/sbuf_test.c $(SRC_DIR)/sbuf.c \
                                $(SRC_DIR)/cap.c src/sbuf.h include/cap.h \
                                include/spinlock.h src/mmu.h src/physmem.h \
                                | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -DSBUF_HOST_TEST -DMMU_HOST_TEST \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/sbuf_test.c $(SRC_DIR)/sbuf.c $(SRC_DIR)/cap.c -o $@

sbuf-fuzz: $(BUILD_DIR)/sbuf_test_libfuzzer
	$(BUILD_DIR)/sbuf_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# Zero-copy IPC ring harness (src/ipc_ring.c + src/cap.c). Standalone mode runs
# deterministic regressions for the CAP_TYPE_IPC_RING gate (type, rights/role,
# owner CSpace, bounded range, no-derive), create validation and page
# accounting, cross-CSpace endpoint isolation, mapping protection (control RW
# both ends, data RW producer / read-only consumer), the lock-free SPSC
# protocol over shared memory (zero kernel payload copy), doorbell/notify and
# wait-probe readiness (AGAIN/READY/ECLOSED/EPROTO), revoke/delete/purge
# teardown (EOF/closed, windows unmapped, pages freed only when both ends are
# gone), the same-CSpace syscall shape, a 4-thread concurrent create/map/destroy
# stress, and a real two-thread SPSC zero-copy stream; built with
# -DIPC_RING_HOST_TEST -DMMU_HOST_TEST -DSTANDALONE and run by
# `make ipc-ring-stress`. The default libFuzzer target drives the ring API state
# machine with randomized operations and checks the ring/mapping/page
# accounting invariants after every step; run by `make ipc-ring-fuzz`.
$(BUILD_DIR)/ipc_ring_test: tests/ipc_ring_test.c $(SRC_DIR)/ipc_ring.c \
                            $(SRC_DIR)/cap.c src/ipc_ring.h \
                            include/ipc_ring_proto.h include/cap.h \
                            include/spinlock.h src/mmu.h src/physmem.h \
                            | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -DIPC_RING_HOST_TEST -DMMU_HOST_TEST \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/ipc_ring_test.c $(SRC_DIR)/ipc_ring.c $(SRC_DIR)/cap.c -o $@

ipc-ring-stress: $(BUILD_DIR)/ipc_ring_test
	$(BUILD_DIR)/ipc_ring_test

$(BUILD_DIR)/ipc_ring_test_libfuzzer: tests/ipc_ring_test.c \
                                $(SRC_DIR)/ipc_ring.c $(SRC_DIR)/cap.c \
                                src/ipc_ring.h include/ipc_ring_proto.h \
                                include/cap.h include/spinlock.h src/mmu.h \
                                src/physmem.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -DIPC_RING_HOST_TEST -DMMU_HOST_TEST \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -Iinclude -Isrc \
	    tests/ipc_ring_test.c $(SRC_DIR)/ipc_ring.c $(SRC_DIR)/cap.c -o $@

ipc-ring-fuzz: $(BUILD_DIR)/ipc_ring_test_libfuzzer
	$(BUILD_DIR)/ipc_ring_test_libfuzzer -runs=5000000 -timeout=30 -max_len=128

# IPC wake chain harness (src/ipc.c + src/sched.c + src/cpu.c). Standalone mode
# runs a deterministic lost-wakeup regression through the real sched generation
# mechanism plus a concurrent producer/consumer queue stress; built with
# -DSTANDALONE and run by `make ipc-wake-stress`. The default libFuzzer target
# drives a single-threaded IPC state machine with random payloads and transfer
# types (ASan/UBSan) and is run by `make ipc-wake-fuzz`.
$(BUILD_DIR)/ipc_wake_fuzz: tests/ipc_wake_fuzz.c $(SRC_DIR)/ipc.c \
                            $(SRC_DIR)/ipc.h $(SRC_DIR)/sched.c \
                            $(SRC_DIR)/sched.h $(SRC_DIR)/task.h \
                            $(SRC_DIR)/mmu.h $(SRC_DIR)/smp.h \
                            $(SRC_DIR)/smp_defs.h $(SRC_DIR)/cpu.c \
                            $(SRC_DIR)/cpu.h $(SRC_DIR)/physmem.h \
                            $(SRC_DIR)/bkfs.h $(SRC_DIR)/cred.h \
                            $(SRC_DIR)/spinlock.h \
                            include/spinlock.h | $(BUILD_DIR)
	$(HOSTCC) -std=c11 -Wall -Wextra -pthread -DSTANDALONE \
	    -fsanitize=address,undefined -fno-omit-frame-pointer \
	    -DIPC_HOST_TEST -DSCHED_HOST_TEST -DCPU_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/ipc_wake_fuzz.c $(SRC_DIR)/ipc.c $(SRC_DIR)/sched.c \
	    $(SRC_DIR)/cpu.c -o $@

$(BUILD_DIR)/ipc_wake_fuzz_libfuzzer: tests/ipc_wake_fuzz.c $(SRC_DIR)/ipc.c \
                            $(SRC_DIR)/ipc.h $(SRC_DIR)/sched.c \
                            $(SRC_DIR)/sched.h $(SRC_DIR)/task.h \
                            $(SRC_DIR)/mmu.h $(SRC_DIR)/smp.h \
                            $(SRC_DIR)/smp_defs.h $(SRC_DIR)/cpu.c \
                            $(SRC_DIR)/cpu.h $(SRC_DIR)/physmem.h \
                            $(SRC_DIR)/bkfs.h $(SRC_DIR)/cred.h \
                            $(SRC_DIR)/spinlock.h \
                            include/spinlock.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -pthread \
	    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
	    -DIPC_HOST_TEST -DSCHED_HOST_TEST -DCPU_HOST_TEST \
	    -iquote $(SRC_DIR) -Iinclude \
	    tests/ipc_wake_fuzz.c $(SRC_DIR)/ipc.c $(SRC_DIR)/sched.c \
	    $(SRC_DIR)/cpu.c -o $@

ipc-wake-stress: $(BUILD_DIR)/ipc_wake_fuzz
	$(BUILD_DIR)/ipc_wake_fuzz

ipc-wake-fuzz: $(BUILD_DIR)/ipc_wake_fuzz_libfuzzer
	$(BUILD_DIR)/ipc_wake_fuzz_libfuzzer -runs=5000000 -timeout=30 -max_len=64

clean:
	rm -rf $(BUILD_DIR)
	rm -f $(MEDIA_IMG)
	rm -f $(NET_PCAP)
