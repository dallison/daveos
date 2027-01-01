#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Arch-neutral CPU primitives.
 *
 * Implemented for the active ISA under arch/<isa>/ (AArch64: cpu.cc,
 * timer_asm.S, memory_barrier.S, smp.S). Portable kernel code uses only these
 * names: no system-register names (TPIDR_EL1, DAIF, SP_EL0, MDSCR_EL1 …), no
 * barrier mnemonics, no instruction encodings. Trap frames, the interrupt
 * controller, the MMU and context-switch assembly stay in arch/<isa>/.
 */
extern "C" {

void cpu_enable_irqs(void);
void cpu_disable_irqs(void);

/* Save IRQ-mask state, mask IRQs; pair with cpu_irq_restore (opaque flags). */
[[nodiscard]] uint64_t cpu_irq_save(void);
void cpu_irq_restore(uint64_t flags);

/* Halt until the next interrupt. */
void cpu_wait_for_interrupt(void);

/* Spin-wait hint: the caller is polling a shared word. */
void cpu_relax(void);
/* Sleep until another CPU sends an event; cpu_send_event wakes all sleepers. */
void cpu_wait_for_event(void);
void cpu_send_event(void);

/*
 * Power off / reset the machine (AArch64: PSCI SYSTEM_OFF / SYSTEM_RESET).
 * On QEMU virt this exits the emulator back to the host shell.
 */
[[noreturn]] void cpu_power_off(void);
[[noreturn]] void cpu_reboot(void);

/* Per-CPU base pointer (CpuLocal *). Set once per CPU at bring-up. */
uint64_t cpu_percpu_base(void);

/* User-mode thread pointer (TLS base). */
uint64_t cpu_get_user_tls(void);
void cpu_set_user_tls(uint64_t tp);

/* User-mode stack pointer. */
uint64_t cpu_get_user_sp(void);
void cpu_set_user_sp(uint64_t sp);

/* Kernel stack pointer of the current CPU. */
uint64_t cpu_get_sp(void);

/* Execute an undefined instruction. Used by crash-test diagnostics. */
[[noreturn]] void cpu_undefined_instruction(void);

/* Faulting virtual address from the last data/instruction abort. */
uint64_t cpu_get_fault_va(void);

/* Publish a newly written 4 KiB code page via its page-aligned kernel VA. */
void cpu_sync_exec_page(uintptr_t kernel_va);

/* Invalidate local instruction fetches; does not clean dirty data lines. */
void cpu_icache_sync(void);

/* Full memory barrier, inner shareable. Virtio rings, MMIO order, SMP. */
void cpu_memory_barrier(void);

/* Full-system completion barrier for non-coherent peripherals. */
void cpu_dma_barrier(void);

/* Make a DMA write to |va| visible to the CPU. */
void cpu_dcache_invalidate_va(uintptr_t va);
/* Push a CPU write at |va| out to the point of coherency for DMA. */
void cpu_dcache_clean_va(uintptr_t va);
/* Same ops over [va, va+bytes), with one DSB at the end. */
void cpu_dcache_invalidate_range(uintptr_t va, size_t bytes);
void cpu_dcache_clean_range(uintptr_t va, size_t bytes);
/* Clean lines without a trailing DSB (caller issues one barrier after a batch). */
void cpu_dcache_clean_lines(uintptr_t va, size_t bytes);

/* Enable FP/SIMD for kernel and user code on this CPU. */
void cpu_enable_fpu(void);

/*
 * Performance monitors on this CPU. cpu_pmu_init runs once per CPU at
 * bring-up. cpu_pmu_sample folds the hardware counters into 64-bit totals
 * (call from the timer tick and before reading). Unavailable PMU leaves
 * the totals at 0 and cpu_pmu_available() false.
 */
void cpu_pmu_init(void);
void cpu_pmu_sample(void);
[[nodiscard]] bool cpu_pmu_available(void);

struct CpuPmuCounts {
  uint64_t cycles = 0;
  uint64_t inst = 0;
  uint64_t l1d_refill = 0;
  uint64_t l2d_refill = 0;
  uint64_t tlb_refill = 0;
};
void cpu_pmu_counts(uint32_t index, CpuPmuCounts* out);

/* TLB invalidations issued by this kernel (shootdowns and local flushes). */
[[nodiscard]] uint64_t cpu_tlb_shootdowns(void);
void cpu_tlb_shootdowns_reset(void);

/*
 * Invalidate user translations on every CPU in the inner-shareable domain.
 * |va| is a page-aligned virtual address in the active user space.
 */
void cpu_tlb_invalidate_va(uintptr_t va);
void cpu_tlb_invalidate_all(void);

/* Arm (true) or disarm (false) EL0 instruction single-step on this CPU. */
void cpu_single_step_arm(bool armed);

/* Architecture name as reported by uname(2) and /proc. */
const char* cpu_arch_name(void);
/*
 * Identify the CPU running this code and record its identification
 * registers under |index|. Called once per CPU, on that CPU, at bring-up.
 */
void cpu_identify(uint32_t index);

/*
 * /proc/cpuinfo lines for CPU |index| after its "processor" line (model,
 * feature, implementer, part and revision fields), each newline-terminated,
 * ending in a blank line. Writes at most buflen - 1 bytes and a NUL; returns
 * the bytes written.
 */
size_t cpu_info_fields(uint32_t index, char* buf, size_t buflen);

/*
 * Privileged Access Never. cpu_pan_init runs once on each CPU after
 * cpu_identify. cpu_pan_self_check faults a kernel load of an EL0 page
 * and checks that the same frame is still readable through the direct map.
 */
void cpu_pan_init(void);
void cpu_pan_self_check(void);
void cpu_sctlr_enable_wxn(void);
void cpu_sctlr_enable_stack_align(void);
/* Replacement ELR if |elr| is the self-check's load, else 0. */
uint64_t cpu_pan_probe_resume(uint64_t elr);

/* CRC-32 (IEEE, reflected) with a hardware instruction when available. */
[[nodiscard]] bool cpu_has_crc32(void);
[[nodiscard]] uint32_t cpu_crc32_update(uint32_t crc, const uint8_t* data,
                                        size_t length);
}
