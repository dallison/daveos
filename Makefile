# DaveOS — aarch64 kernel built entirely with DaveCC / daveld.
#
# Requires:
#   - DaveCC tree at $(DAVECC_ROOT) (default: ~/c_compiler)
#   - qemu-system-aarch64 (brew install qemu)

DAVECC_ROOT ?= $(HOME)/c_compiler
export DAVECC_ROOT
export PATH := $(DAVECC_ROOT)/bin:$(PATH)

CC      := davecc-aarch64
QEMU    ?= qemu-system-aarch64
MACHINE ?= virt
CPU     ?= cortex-a72

BUILD   := build
KERNEL  := $(BUILD)/kernel.elf
LDSCRIPT := linker/qemu-virt.ld

SRCS := \
	kernel/boot.S \
	kernel/vectors.S \
	kernel/exceptions.c \
	kernel/gic.c \
	kernel/irq.c \
	kernel/timer.c \
	kernel/timer_asm.S \
	kernel/heap.c \
	kernel/mmu.c \
	kernel/mmu_enable.S \
	kernel/main.c \
	kernel/uart.c \
	kernel/syscalls.c

# Use DaveCC's libc/C++ runtime (linked by davecc-aarch64), daveld (default),
# and our bare-metal entry + QEMU virt layout.
# -g currently leaves unresolved __DW_DIE* symbols with daveld; omit for now.
CFLAGS := -static -O2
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
