//
// Program MAIR/TCR/TTBR0+TTBR1 and enable the MMU (+ later caches).
// x0 = TTBR0 root (boot L0 for T0SZ=16 identity)
// x1 = TTBR1 root (shared L1 for T1SZ=25 high half)
//
// Enable translation first. Once running high, enable caches with RAM
// mapped Normal WB and the board's MMIO mapped Device.
//

  .text

  .global mmu_enable
  .type mmu_enable, @function
mmu_enable:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  mov x3, x1                     // L1 PA
  mov x4, x0                     // L0 PA

  movz x2, #0xff00
  msr MAIR_EL1, x2

  movz x2, #0x3510
  movk x2, #0xb519, lsl #16
  movk x2, #0x2, lsl #32
  msr TCR_EL1, x2

  msr TTBR0_EL1, x4
  msr TTBR1_EL1, x3
  isb

  dsb sy
  tlbi vmalle1
  dsb sy
  ic iallu
  dsb sy
  isb

  // M only — leave C and I clear.
  mrs x1, SCTLR_EL1
  orr x1, x1, #1                 // M
  bic x1, x1, #2                 // A
  orr x1, x1, #(1 << 16)         // nTWI
  orr x1, x1, #(1 << 18)         // nTWE
  movz x2, #8, lsl #16
  bic x1, x1, x2                 // WXN clear
  bic x1, x1, #4                 // C
  bic x1, x1, #0x1000            // I
  msr SCTLR_EL1, x1
  isb

  ldp x29, x30, [sp], #16
  ret

  // After the higher-half jump, discard stale instructions and enable C|I.
  .global mmu_enable_icache
  .type mmu_enable_icache, @function
mmu_enable_icache:
  stp x29, x30, [sp, #-16]!
  mov x29, sp

  dsb sy
  ic iallu
  dsb sy
  isb

  // Exclusive stores to shareable RAM can fail indefinitely on BCM2711
  // with the D-cache off. Enable it before C++ guards and kernel locks.
  mrs x0, SCTLR_EL1
  orr x0, x0, #4                 // C
  orr x0, x0, #0x1000            // I
  // EL0 JITs and __clear_cache need DC CVAU / IC IVAU and CTR_EL0.
  orr x0, x0, #(1 << 26)         // UCI
  orr x0, x0, #(1 << 15)         // UCT
  msr SCTLR_EL1, x0
  isb

  ldp x29, x30, [sp], #16
  ret

  .global mmu_clean_page
  .type mmu_clean_page, @function
mmu_clean_page:
  // x0 = page PA (called before translation is enabled).
  mov x2, #4096
1:
  dc civac, x0
  add x0, x0, #64
  subs x2, x2, #64
  b.ne 1b
  dsb sy
  ret

  .global mmu_switch_ttbr0
  .type mmu_switch_ttbr0, @function
mmu_switch_ttbr0:
  msr TTBR0_EL1, x0
  isb
  dsb sy
  tlbi vmalle1
  dsb sy
  isb
  ret

  .global mmu_jump_higher_half
  .type mmu_jump_higher_half, @function
mmu_jump_higher_half:
  adr x16, 1f
  movz x17, #0
  movk x17, #0xff80, lsl #32
  movk x17, #0xffff, lsl #48
  add x16, x16, x17
  mov x15, sp
  add x15, x15, x17
  mov sp, x15
  add x30, x30, x17
  dsb sy
  ic iallu
  dsb sy
  isb
  br x16
1:
  ret

  .section ".bss", "aw", @nobits
  .global mmu_l1_table
  .p2align 12
mmu_l1_table:
  .space 4096

  .global mmu_boot_user_l0
  .p2align 12
mmu_boot_user_l0:
  .space 4096

  .global mmu_empty_user_l1
  .p2align 12
mmu_empty_user_l1:
  .space 4096
