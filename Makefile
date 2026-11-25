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
USER_LDSCRIPT := user/link.ld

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
	kernel/elf_load.c \
	kernel/process.c \
	kernel/uaccess.c \
	kernel/heap.c \
	kernel/mmu_enable.S \
	kernel/main.c \
	kernel/uart.c \
	kernel/syscalls.c

USER_PROGRAMS := hello bye fault fork
USER_ELFS := $(addprefix $(BUILD)/user/,$(addsuffix .elf,$(USER_PROGRAMS)))
USER_BLOBS := $(BUILD)/user_blobs.S

PLAT_SRCS := \
	$(PLAT)/mmu.c

SRCS := $(KERNEL_SRCS) $(USER_BLOBS) $(PLAT_SRCS)

CFLAGS := -static -O2 -I$(PLAT) -Ikernel
LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(LDSCRIPT)
USER_CFLAGS := -static -nostdlib
USER_LDFLAGS := -Wl,-e -Wl,_start -Wl,-T -Wl,$(USER_LDSCRIPT)

.PHONY: all clean run qemu

all: $(KERNEL)

$(BUILD) $(BUILD)/user:
	mkdir -p $@

$(BUILD)/user/%.elf: user/%.S $(USER_LDSCRIPT) | $(BUILD)/user
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< -o $@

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

run qemu: $(KERNEL)
	$(QEMU) -M $(MACHINE) -cpu $(CPU) -display none -serial stdio \
		-kernel $(KERNEL)

clean:
	rm -rf $(BUILD)
