# DaveOS — multi-arch OS built with DaveCC / daveld (no clang/gcc).
#
# Preferred:  bazel build //:kernel && bazel run //:qemu
# This Makefile remains a thin PATH-based alternative.
#
# Requires:
#   - DaveCC tree at $(DAVECC_ROOT) (default: ~/c_compiler)
#   - qemu-system-aarch64 for ARCH=aarch64 (brew install qemu)
#
# ARCH selects arch/<arch>/; BOARD selects plat/<board>/.

ARCH  ?= aarch64
BOARD ?= qemu-virt

DAVECC_ROOT ?= $(HOME)/c_compiler
export DAVECC_ROOT
export PATH := $(DAVECC_ROOT)/bin:$(PATH)

CC      := davecc-daveos
QEMU    ?= qemu-system-aarch64
# Prefer HVF on Apple Silicon (needs GICv3); else TCG + GICv2.
ifeq ($(shell $(QEMU) -accel help 2>/dev/null | grep -qw hvf && echo yes),yes)
MACHINE ?= virt,gic-version=3
CPU     ?= host
ACCEL   ?= -accel hvf
GIC_BOOTARG ?= daveos.gic=v3
else
MACHINE ?= virt
CPU     ?= cortex-a72
ACCEL   ?= -accel tcg
GIC_BOOTARG ?=
endif

BUILD   := build
KERNEL  := $(BUILD)/kernel.elf
ARCH_DIR := arch/$(ARCH)
PLAT    := plat/$(BOARD)
USER_DIR := user/$(ARCH)
LDSCRIPT := $(PLAT)/link.ld
USER_LDSCRIPT := $(USER_DIR)/link.ld

ARCH_SRCS := \
	$(ARCH_DIR)/boot.S \
	$(ARCH_DIR)/vectors.S \
	$(ARCH_DIR)/cpu.cc \
	$(ARCH_DIR)/crc32_hw.cc \
	$(ARCH_DIR)/esr.cc \
	$(ARCH_DIR)/exceptions.cc \
	$(ARCH_DIR)/fault.cc \
	$(ARCH_DIR)/gic.cc \
	$(ARCH_DIR)/gic_asm.S \
	$(ARCH_DIR)/timer_asm.S \
	$(ARCH_DIR)/memory_barrier.S \
	$(ARCH_DIR)/smp.S \
	$(ARCH_DIR)/smp.cc \
	$(ARCH_DIR)/context.S \
	$(ARCH_DIR)/el0.S \
	$(ARCH_DIR)/mmu_enable.S \
	$(ARCH_DIR)/pgtable.cc \
	$(ARCH_DIR)/uthread.cc

KERNEL_SRCS := \
	kernel/cmdline.cc \
	kernel/fault.cc \
	kernel/irq.cc \
	kernel/timer.cc \
	kernel/percpu.cc \
	kernel/klock.cc \
	kernel/smp.cc \
	kernel/sched.cc \
	kernel/syscall.cc \
	kernel/pmm.cc \
	kernel/vmm.cc \
	kernel/elf_load.cc \
	kernel/process.cc \
	kernel/uaccess.cc \
	kernel/userimg.cc \
	kernel/vfs.cc \
	kernel/device.cc \
	kernel/block.cc \
	kernel/davefs.cc \
	kernel/ext4.cc \
	kernel/sysfs.cc \
	kernel/net.cc \
	kernel/dev_registry.cc \
	kernel/virtio_blk.cc \
	kernel/virtio_console.cc \
	kernel/unixsock.cc \
	kernel/eventfd.cc \
	kernel/timerfd.cc \
	kernel/epoll.cc \
	kernel/mutex.cc \
	kernel/heap.cc \
	kernel/main.cc \
	kernel/uart.cc \
	kernel/syscalls.cc

USER_ASM := hello bye fault fork cow mem exec fs pipe signal sighandler sigmask sigstop eventfd timerfd poll select epoll sendfd
USER_C := libc_demo
USER_PROGRAMS := $(USER_ASM) $(USER_C)
USER_ELFS := $(addprefix $(BUILD)/user/,$(addsuffix .elf,$(USER_PROGRAMS)))
USER_BLOBS := $(BUILD)/user_blobs.S
USER_CRT0 := $(USER_DIR)/crt0.S
USER_LIBC_LDSCRIPT := $(USER_DIR)/link_libc.ld
LIBC_DAVEOS ?= $(DAVECC_ROOT)/bazel-bin/libc/libcdaveos.a

PLAT_SRCS := \
	$(PLAT)/mmu.cc

SRCS := $(ARCH_SRCS) $(KERNEL_SRCS) $(USER_BLOBS) $(PLAT_SRCS)

CFLAGS := -static -O2 -std=c++26 -fno-exceptions \
	-I$(PLAT) -Ikernel -I$(ARCH_DIR)
LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(LDSCRIPT)
USER_CFLAGS := -static -nostdlib
USER_LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(USER_LDSCRIPT)
USER_LIBC_CFLAGS := -static -nostdlib -O2 -isystem $(DAVECC_ROOT)/libc/include
USER_LIBC_LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(USER_LIBC_LDSCRIPT)

.PHONY: all clean run qemu smoke uboot-smoke

all: $(KERNEL)

$(BUILD) $(BUILD)/user:
	mkdir -p $@

$(BUILD)/user/%.elf: $(USER_DIR)/%.S $(USER_LDSCRIPT) | $(BUILD)/user
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< -o $@

$(BUILD)/user/libc_demo.elf: $(USER_DIR)/libc_demo.c $(USER_CRT0) \
		$(USER_LIBC_LDSCRIPT) $(LIBC_DAVEOS) | $(BUILD)/user
	$(CC) $(USER_LIBC_CFLAGS) $(USER_LIBC_LDFLAGS) \
		$(USER_CRT0) $(USER_DIR)/libc_demo.c $(LIBC_DAVEOS) -o $@

$(USER_BLOBS): $(USER_ELFS) | $(BUILD)
	@echo '  .section ".rodata.user_elf", "a"' > $@
	@for p in $(USER_PROGRAMS); do \
	  echo "  .global user_$${p}_elf" >> $@; \
	  echo "  .global user_$${p}_elf_end" >> $@; \
	  echo "  .p2align 3" >> $@; \
	  echo "user_$${p}_elf:" >> $@; \
	  echo "  .incbin \"user/$${p}.elf\"" >> $@; \
	  echo "user_$${p}_elf_end:" >> $@; \
	done

$(BUILD)/kernel.high.elf: $(SRCS) $(LDSCRIPT) | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRCS) -o $@

$(KERNEL): $(BUILD)/kernel.high.elf tools/elf_phys_load.py
	python3 tools/elf_phys_load.py $(BUILD)/kernel.high.elf $@

DISK_IMG := $(BUILD)/rootfs.img
PERSIST_IMG := /tmp/daveos_rootfs.img
MKEXT4 := tools/mkext4.py

$(DISK_IMG): $(USER_ELFS) $(MKEXT4) | $(BUILD)
	python3 $(MKEXT4) -o $@ --blocks 2097152 --ninodes 1024 --with-ramdisk-dev \
		$(foreach p,$(USER_PROGRAMS),--bin $(p)=$(BUILD)/user/$(p).elf)

# Fixed PA must match BOARD_FDT_FALLBACK_PHYS (plat/qemu-virt/board.h).
FDT_FALLBACK_PHYS ?= 0x47e00000
MKBOOTARGS ?= tools/mkbootargs_dtb.py

$(BUILD)/bootargs_shell.dtb $(BUILD)/bootargs_smoke.dtb: $(MKBOOTARGS) | $(BUILD)
	python3 $(MKBOOTARGS) -o $(BUILD)/bootargs_shell.dtb \
		"daveos.mode=shell daveos.epoch=$$(date -u +%s)"
	python3 $(MKBOOTARGS) -o $(BUILD)/bootargs_smoke.dtb \
		"daveos.mode=smoke daveos.epoch=$$(date -u +%s)"

# Merge pristine build into persistent image so /home survives rebuilds.
$(PERSIST_IMG): $(DISK_IMG) $(MKEXT4)
	python3 $(MKEXT4) --merge-from $(DISK_IMG) -o $(PERSIST_IMG)
	chmod u+w $(PERSIST_IMG)

run qemu: $(KERNEL) $(PERSIST_IMG) $(MKBOOTARGS)
	@EPOCH=$$(date -u +%s); \
	python3 $(MKBOOTARGS) --rng-seed-from-host -o $(BUILD)/bootargs_shell.dtb \
		"daveos.mode=shell daveos.epoch=$$EPOCH $(GIC_BOOTARG)"; \
	$(QEMU) -M $(MACHINE) -cpu $(CPU) $(ACCEL) -m 512 -display none -serial none \
		-chardev stdio,id=cons,signal=off \
		-device virtio-serial-device \
		-device virtconsole,chardev=cons \
		-global virtio-mmio.force-legacy=false \
		-drive if=none,file=$(PERSIST_IMG),format=raw,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-netdev user,id=net0 \
		-device virtio-net-device,netdev=net0 \
		-device loader,file=$(BUILD)/bootargs_shell.dtb,addr=$(FDT_FALLBACK_PHYS),force-raw=on \
		-kernel $(KERNEL)

smoke: $(KERNEL) $(DISK_IMG) $(MKBOOTARGS)
	@EPOCH=$$(date -u +%s); \
	python3 $(MKBOOTARGS) --rng-seed-from-host -o $(BUILD)/bootargs_smoke.dtb \
		"daveos.mode=smoke daveos.ncpu=1 daveos.epoch=$$EPOCH $(GIC_BOOTARG)"; \
	$(QEMU) -M $(MACHINE) -cpu $(CPU) $(ACCEL) -smp 1 -m 512 -display none -serial none \
		-chardev stdio,id=cons,signal=off \
		-device virtio-serial-device \
		-device virtconsole,chardev=cons \
		-global virtio-mmio.force-legacy=false \
		-drive if=none,file=$(DISK_IMG),format=raw,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-netdev user,id=net0 \
		-device virtio-net-device,netdev=net0 \
		-device loader,file=$(BUILD)/bootargs_smoke.dtb,addr=$(FDT_FALLBACK_PHYS),force-raw=on \
		-kernel $(KERNEL)

smp: $(KERNEL) $(DISK_IMG) $(MKBOOTARGS)
	@EPOCH=$$(date -u +%s); \
	python3 $(MKBOOTARGS) --rng-seed-from-host -o $(BUILD)/bootargs_smp.dtb \
		"daveos.mode=smp daveos.ncpu=2 daveos.epoch=$$EPOCH $(GIC_BOOTARG)"; \
	$(QEMU) -M $(MACHINE) -cpu $(CPU) $(ACCEL) -smp 2 -m 512 -display none -serial none \
		-chardev stdio,id=cons,signal=off \
		-device virtio-serial-device \
		-device virtconsole,chardev=cons \
		-global virtio-mmio.force-legacy=false \
		-drive if=none,file=$(DISK_IMG),format=raw,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-netdev user,id=net0 \
		-device virtio-net-device,netdev=net0 \
		-device loader,file=$(BUILD)/bootargs_smp.dtb,addr=$(FDT_FALLBACK_PHYS),force-raw=on \
		-kernel $(KERNEL)

smp-tcg: $(KERNEL) $(DISK_IMG) $(MKBOOTARGS)
	@EPOCH=$$(date -u +%s); \
	python3 $(MKBOOTARGS) --rng-seed-from-host -o $(BUILD)/bootargs_smp_tcg.dtb \
		"daveos.mode=smp daveos.ncpu=2 daveos.epoch=$$EPOCH"; \
	$(QEMU) -M virt -cpu cortex-a72 -accel tcg -smp 2 -m 512 -display none -serial none \
		-chardev stdio,id=cons,signal=off \
		-device virtio-serial-device \
		-device virtconsole,chardev=cons \
		-global virtio-mmio.force-legacy=false \
		-drive if=none,file=$(DISK_IMG),format=raw,id=hd0 \
		-device virtio-blk-device,drive=hd0 \
		-netdev user,id=net0 \
		-device virtio-net-device,netdev=net0 \
		-device loader,file=$(BUILD)/bootargs_smp_tcg.dtb,addr=$(FDT_FALLBACK_PHYS),force-raw=on \
		-kernel $(KERNEL)

# Preferred multi-stage path is Bazel: bazel build //:qemu_uboot_smoke
uboot-smoke:
	bazel build //:qemu_uboot_smoke && bazel-bin/qemu_uboot_smoke.sh

clean:
	rm -rf $(BUILD)
