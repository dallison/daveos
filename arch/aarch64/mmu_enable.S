//
// Program MAIR/TCR/TTBR0+TTBR1 and enable the MMU + caches.
// x0 = TTBR0 root (boot L0 for T0SZ=16 identity)
// x1 = TTBR1 root (shared L1 for T1SZ=25 high half)
//

  .text
  .global mmu_enable
  .type mmu_enable, @function

mmu_enable:
  mov x3, x1                     // preserve TTBR1 root

  // MAIR_EL1: Attr0 = Device-nGnRnE (0x00), Attr1 = Normal WB (0xff)
  movz x2, #0xff00
  msr MAIR_EL1, x2

  // TCR_EL1:
  //   T0SZ=16 (48-bit user) / T1SZ=25 (39-bit kernel half),
  //   IRGN/ORGN=WBWA, SH=Inner, TG0=4K (00), TG1=4K (10),
  //   IPS=40-bit (010). Both regimes enabled (EPD0/EPD1 clear).
  // Encoded value: 0x00000002_B5193510
  movz x2, #0x3510
  movk x2, #0xb519, lsl #16
  movk x2, #0x2, lsl #32
  msr TCR_EL1, x2

  msr TTBR0_EL1, x0
  msr TTBR1_EL1, x3
  isb

  dsb sy
  tlbi vmalle1
  dsb sy
  ic iallu
  dsb sy
  isb

  mrs x1, SCTLR_EL1
  orr x1, x1, #1                 // M
  orr x1, x1, #4                 // C
  orr x1, x1, #0x1000            // I
  bic x1, x1, #2                 // A
  orr x1, x1, #(1 << 16)         // nTWI: EL0 WFI executes (no trap to SIGILL)
  orr x1, x1, #(1 << 18)         // nTWE: EL0 WFE executes (no trap to SIGILL)
  movz x2, #8, lsl #16           // WXN
  bic x1, x1, x2
  msr SCTLR_EL1, x1
  isb

  ret

  .global mmu_switch_ttbr0
  .type mmu_switch_ttbr0, @function
mmu_switch_ttbr0:
  // x0 = physical address of user (or empty) L0 root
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
  // PC/SP/LR are still physical; add KERNEL_VA_BASE (0xffffff8000000000).
  // LR must be elevated too: a plain ret after br would land back in the
  // low half, and the later empty-TTBR0 switch would prefetch-abort.
  // Use x15/x16/x17: ADD (shifted register) treats 31 as XZR, not SP.
  adr x16, 1f
  movz x17, #0
  movk x17, #0xff80, lsl #32
  movk x17, #0xffff, lsl #48
  add x16, x16, x17
  mov x15, sp
  add x15, x15, x17
  mov sp, x15
  add x30, x30, x17
  br x16
1:
  ret

  .section ".bss", "aw", @nobits
  .global mmu_l1_table
  .p2align 12
mmu_l1_table:
  .space 4096

  /* Early-boot TTBR0 root (T0SZ=16): L0[0] points at mmu_l1_table. */
  .global mmu_boot_user_l0
  .p2align 12
mmu_boot_user_l0:
  .space 4096

  .global mmu_empty_user_l1
  .p2align 12
mmu_empty_user_l1:
  .space 4096
