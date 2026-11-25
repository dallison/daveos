//
// Program MAIR/TCR/TTBR0 and enable the MMU + caches.
// x0 = physical address of the level-1 table (identity-mapped).
//
// TLBI / IC are not yet named in DaveCC's assembler, so those use encodings.
//

  .text
  .global mmu_enable
  .type mmu_enable, @function

mmu_enable:
  // MAIR_EL1: Attr0 = Device-nGnRnE (0x00), Attr1 = Normal WB (0xff)
  movz x1, #0xff00
  msr S3_0_C10_C2_0, x1          // MAIR_EL1

  // TCR_EL1 = 0x00823519:
  //   T0SZ=25, IRGN0/ORGN0=WBWA, SH0=Inner Shareable, TG0=4K,
  //   IPS=40-bit, EPD1=1 (disable TTBR1)
  movz x1, #0x3519
  movk x1, #0x82, lsl #16
  msr S3_0_C2_C0_2, x1           // TCR_EL1

  // TTBR0_EL1 = L1 table (already 4K-aligned)
  msr S3_0_C2_C0_0, x0           // TTBR0_EL1
  isb

  // Invalidate TLB and I-cache before turning the MMU on.
  dsb sy
  .word 0xd508871f               // tlbi vmalle1
  dsb sy
  .word 0xd508751f               // ic iallu
  dsb sy
  isb

  // SCTLR_EL1: set M|C|I, clear A. Use plain immediates — DaveCC currently
  // mis-encodes #(1 << n) forms for some n.
  mrs x1, SCTLR_EL1
  orr x1, x1, #1                 // M
  orr x1, x1, #4                 // C
  orr x1, x1, #0x1000            // I
  bic x1, x1, #2                 // A
  msr SCTLR_EL1, x1
  isb

  ret

  // 4K-aligned level-1 translation table (512 x 8-byte entries).
  .section ".bss", "aw", @nobits
  .global mmu_l1_table
  .p2align 12
mmu_l1_table:
  .space 4096
