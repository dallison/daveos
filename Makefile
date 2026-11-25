# DaveOS — aarch64 kernel built entirely with DaveCC / daveld.
#
# Requires:
#   - DaveCC tree at $(DAVECC_ROOT) (default: ~/c_compiler)
#   - qemu-system-aarch64 (brew install qemu)
#
# Board selection (default: QEMU virt). Add plat/<name>/ for new boards.
BOARD ?= qemu-virt

DAVECC_ROOT ?= $(HOME)/c_compiler
export DAVECC_ROOT
export PATH := $(DAVECC_ROOT)/bin:$(PATH)

CC      := davecc-daveos
QEMU    ?= qemu-system-aarch64
MACHINE ?= virt
CPU     ?= cortex-a72

BUILD   := build
KERNEL  := $(BUILD)/kernel.elf
PLAT    := plat/$(BOARD)
LDSCRIPT := $(PLAT)/link.ld

KERNEL_SRCS := \
	kernel/boot.S \
	kernel/vectors.S \
	kernel/exceptions.c \
	kernel/gic.c \
	kernel/irq.c \
	kernel/timer.c \
	kernel/timer_asm.S \
	kernel/sched.c \
	kernel/context.S \
	kernel/el0.S \
	kernel/syscall.c \
	kernel/pmm.c \
	kernel/vmm.c \
	kernel/process.c \
	kernel/uaccess.c \
	kernel/heap.c \
	kernel/mmu_enable.S \
	kernel/main.c \
	kernel/uart.c \
	kernel/syscalls.c

USER_SRCS := \
	user/hello.S \
	user/bye.S \
	user/fault.S

PLAT_SRCS := \
	$(PLAT)/mmu.c

SRCS := $(KERNEL_SRCS) $(USER_SRCS) $(PLAT_SRCS)

# Use DaveCC's libc/C++ runtime (linked by davecc-aarch64), daveld (default),
# and the selected board's linker script + include path.
# -g currently leaves unresolved __DW_DIE* symbols with daveld; omit for now.
CFLAGS := -static -O2 -I$(PLAT) -Ikernel
LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(LDSCRIPT)

.PHONY: all clean run qemu

all: $(KERNEL)

$(BUILD):
	mkdir -p $(BUILD)

$(KERNEL): $(SRCS) $(LDSCRIPT) | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRCS) -o $@

run qemu: $(KERNEL)
	$(QEMU) -M $(MACHINE) -cpu $(CPU) -display none -serial stdio \
		-kernel $(KERNEL)

clean:
	rm -rf $(BUILD)
