#pragma once

#include <stdint.h>

/*
 * Arch-neutral CPU primitives.
 *
 * Implemented for the active ISA under arch/<isa>/ (AArch64: timer_asm.S,
 * memory_barrier.S). Portable kernel code should use only these names —
 * not TPIDR_EL0 / SP_EL0 / FAR_EL1 / DAIF. Trap frames, MMU setup, the IRQ
 * controller, and context-switch assembly stay in arch/<isa>/.
 */
extern "C" {

void cpu_enable_irqs(void);
void cpu_disable_irqs(void);

/* Save IRQ-mask state, mask IRQs; pair with cpu_irq_restore (opaque flags). */
[[nodiscard]] uint64_t cpu_irq_save(void);
void cpu_irq_restore(uint64_t flags);

/* Halt until the next interrupt (AArch64 WFI). */
void cpu_wait_for_interrupt(void);

/*
 * Power off / reset the machine (AArch64: PSCI SYSTEM_OFF / SYSTEM_RESET).
 * On QEMU virt this exits the emulator back to the host shell.
 */
[[noreturn]] void cpu_power_off(void);
[[noreturn]] void cpu_reboot(void);

/* User-mode TLS pointer (AArch64 TPIDR_EL0). */
uint64_t cpu_get_user_tls(void);
void cpu_set_user_tls(uint64_t tp);

/* User-mode stack pointer (AArch64 SP_EL0). */
uint64_t cpu_get_user_sp(void);
void cpu_set_user_sp(uint64_t sp);

/* Faulting virtual address from the last data/instruction abort. */
uint64_t cpu_get_fault_va(void);

/* After writing instructions through the D-cache, sync I-fetch. */
void cpu_icache_sync(void);

/* Full system memory barrier (AArch64: dmb ish). Virtio rings, MMIO order. */
void cpu_memory_barrier(void);

/* Make a DMA write to |va| visible to the CPU (AArch64: dc civac + dsb). */
void cpu_dcache_invalidate_va(uintptr_t va);
/* Push a CPU write at |va| out to PoC for DMA (AArch64: dc cvac + dsb). */
void cpu_dcache_clean_va(uintptr_t va);

/* AArch64 MDSCR_EL1 (monitor debug); used for EL0 software single-step. */
uint64_t cpu_mdscr_el1_get(void);
void cpu_mdscr_el1_set(uint64_t val);

}
