//
// Secondary CPU entry (MMU off, PC-relative) and PSCI CPU_ON.
// QEMU virt powers extra CPUs off until CPU_ON. The mailbox is published
// by the boot CPU; this code loads the shared kernel L1, turns the MMU on,
// and jumps to the high half before C runs.
//

  .text

  .global secondary_entry
  .type secondary_entry, @function
secondary_entry:
  msr DAIFSet, #0xf

  adrp x1, smp_mail
  add x1, x1, :lo12:smp_mail
  ldr x9, [x1]            // boot L0 physical address (TTBR0)
  ldr x2, [x1, #8]        // L1 physical address (TTBR1)
  ldr x3, [x1, #16]       // virtual stack top
  ldr x4, [x1, #24]       // CpuLocal virtual address

  // KERNEL_VA_BASE
  movz x17, #0
  movk x17, #0xff80, lsl #32
  movk x17, #0xffff, lsl #48
  sub x5, x3, x17
  mov sp, x5

  // MAIR / TCR match mmu_enable (T0SZ=16 / T1SZ=25).
  movz x6, #0xff00
  msr MAIR_EL1, x6
  movz x6, #0x3510
  movk x6, #0xb519, lsl #16
  movk x6, #0x2, lsl #32
  msr TCR_EL1, x6

  msr TTBR0_EL1, x9
  msr TTBR1_EL1, x2
  isb
  dsb sy
  tlbi vmalle1
  dsb sy
  ic iallu
  dsb sy
  isb

  mrs x6, SCTLR_EL1
  orr x6, x6, #1
  orr x6, x6, #4
  orr x6, x6, #0x1000
  bic x6, x6, #2
  orr x6, x6, #(1 << 16)
  orr x6, x6, #(1 << 18)
  movz x7, #8, lsl #16
  bic x6, x6, x7
  msr SCTLR_EL1, x6
  isb

  adr x16, 1f
  add x16, x16, x17
  // ADD (shifted register) treats register 31 as XZR, so raise SP through
  // a general register the way mmu_jump_higher_half does.
  mov x15, sp
  add x15, x15, x17
  mov sp, x15
  br x16
1:
  msr TPIDR_EL1, x4
  bl secondary_c_entry
2:
  wfe
  b 2b

  // int psci_cpu_on(uint64_t mpidr, uint64_t entry_pa, uint64_t context)
  // PSCI 0.2 CPU_ON is 0xC4000003. Try HVC, then SMC, like SYSTEM_OFF.
  .global psci_cpu_on
  .type psci_cpu_on, @function
psci_cpu_on:
  mov x3, x2
  mov x2, x1
  mov x1, x0
  movz x0, #0x0003
  movk x0, #0xc400, lsl #16
  mov x5, x0
  mov x6, x1
  mov x7, x2
  mov x8, x3
  hvc #0
  cbz x0, 1f
  mov x0, x5
  mov x1, x6
  mov x2, x7
  mov x3, x8
  smc #0
1:
  ret

  .global cpu_read_mpidr
  .type cpu_read_mpidr, @function
cpu_read_mpidr:
  mrs x0, S3_0_C0_C0_5           // MPIDR_EL1
  ret

  // Per-CPU base pointer (CpuLocal *), held in TPIDR_EL1.
  .global cpu_percpu_base
  .type cpu_percpu_base, @function
cpu_percpu_base:
  mrs x0, S3_0_C13_C0_4          // TPIDR_EL1
  ret
