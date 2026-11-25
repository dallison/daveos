//
// Program MAIR/TCR/TTBR0 and enable the MMU + caches.
// x0 = physical address of the level-1 table (identity-mapped).
//

  .text
  .global mmu_enable
  .type mmu_enable, @function

mmu_enable:
  // MAIR_EL1: Attr0 = Device-nGnRnE (0x00), Attr1 = Normal WB (0xff)
  movz x1, #0xff00
  msr MAIR_EL1, x1

  // TCR_EL1 = 0x00823519:
  //   T0SZ=25, IRGN0/ORGN0=WBWA, SH0=Inner Shareable, TG0=4K,
  //   IPS=40-bit, EPD1=1 (disable TTBR1)
  movz x1, #0x3519
  movk x1, #0x82, lsl #16
  msr TCR_EL1, x1

  // TTBR0_EL1 = L1 table (already 4K-aligned)
  msr TTBR0_EL1, x0
  isb

  // Invalidate TLB and I-cache before turning the MMU on.
  dsb sy
  tlbi vmalle1
  dsb sy
  ic iallu
  dsb sy
  isb

  // SCTLR_EL1: set M|C|I, clear A and WXN (writable must stay executable
  // for the kernel identity map).
  mrs x1, SCTLR_EL1
  orr x1, x1, #1                 // M
  orr x1, x1, #4                 // C
  orr x1, x1, #0x1000            // I
  bic x1, x1, #2                 // A
  movz x2, #8, lsl #16           // WXN
  bic x1, x1, x2
  msr SCTLR_EL1, x1
  isb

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

  // 4K-aligned level-1 translation table (512 x 8-byte entries).
  .section ".bss", "aw", @nobits
  .global mmu_l1_table
  .p2align 12
mmu_l1_table:
  .space 4096
