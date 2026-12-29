//
// If we entered at EL2 (common after Pi firmware / some U-Boot paths),
// drop to EL1h before enabling the EL1 MMU. Enabling SCTLR_EL1 while still
// executing at EL2 leaves instruction fetch in physical / EL2 regime, so a
// later "higher-half" branch to 0xffffff80_xxxx is taken as a bad PA and hangs.
//
// When DAVEOS_CONFIG_SAFETY is set, install an identity stage-2 table and
// leave HCR_EL2.VM set so EL1 runs as a guest of the monitor.
//
// DaveCC asm wants S3_* encodings for EL2 sysregs (named forms unsupported).
//

  .text
  .global maybe_drop_to_el1
  .type maybe_drop_to_el1, @function

maybe_drop_to_el1:
  mrs x1, CurrentEL
  cmp x1, #0x8                   // EL2
  b.ne 2f

  // HCR_EL2.RW = 1 (AArch64 EL1)
  mov x1, #(1 << 31)
#if DAVEOS_CONFIG_SAFETY
  orr x1, x1, #1                 // VM: stage-2 translation
#endif
  msr S3_4_C1_C1_0, x1           // HCR_EL2
  // CPTR_EL2 = 0x33ff (no traps)
  mov x1, #0x33ff
  msr S3_4_C1_C1_2, x1           // CPTR_EL2
  msr S3_4_C1_C1_3, xzr          // HSTR_EL2
  // CNTHCTL_EL2: EL1PCEN | EL1PCTEN
  mrs x1, S3_4_C14_C1_0          // CNTHCTL_EL2
  orr x1, x1, #3
  msr S3_4_C14_C1_0, x1
  msr S3_4_C14_C0_3, xzr         // CNTVOFF_EL2

#if DAVEOS_CONFIG_SAFETY
  // Identity stage-2: 512 x 1 GiB blocks. PA 0-1GiB is Device so UART/GIC
  // stay uncached; RAM and the rest are Normal WB.
  adrp x2, el2_s2_l1
  add x2, x2, :lo12:el2_s2_l1
  mov x3, #0
1:
  lsl x4, x3, #30
  cbnz x3, 3f
  movz x5, #0x4c1                // block|Device-nGnRnE|S2AP RW|AF
  b 4f
3:
  movz x5, #0x7fd                // block|MemAttr WB|S2AP RW|ISH|AF
4:
  orr x4, x4, x5
  str x4, [x2, x3, lsl #3]
  add x3, x3, #1
  cmp x3, #512
  b.lo 1b
  // Physical address of the table: PC-relative adrp already yields PA
  // while the MMU is off.
  msr S3_4_C2_C1_0, x2           // VTTBR_EL2
  // VTCR_EL2: T0SZ=25, SL0=1 (L1), TG0=4K, PS=40-bit, SH/IRGN/ORGN WB
  movz x1, #0x3559
  movk x1, #0x2, lsl #16         // PS=40-bit
  msr S3_4_C2_C1_2, x1           // VTCR_EL2
  dsb sy
  isb
  adrp x1, el2_monitor_live
  add x1, x1, :lo12:el2_monitor_live
  mov w2, #1
  str w2, [x1]
  adrp x1, el2_vectors
  add x1, x1, :lo12:el2_vectors
  msr S3_4_C12_C0_0, x1         // VBAR_EL2
  adrp x1, el2_stack
  add x1, x1, :lo12:el2_stack
  add x1, x1, #4096
  mov sp, x1
  isb
#endif

  // Clean EL1 sctlr before eret (MMU/caches off).
  mov x1, xzr
  msr sctlr_el1, x1
  isb

  // SPSR_EL2 = D,A,I,F + EL1h; ELR_EL2 = 1f
  mov x1, #0x3c5
  msr S3_4_C4_C0_0, x1           // SPSR_EL2
  adr x1, 1f
  msr S3_4_C4_C0_1, x1           // ELR_EL2
#if DAVEOS_CONFIG_SAFETY
  adrp x2, el2_guest_entry
  add x2, x2, :lo12:el2_guest_entry
  str x1, [x2]
#endif
  eret
1:
2:
  ret

  .section ".bss", "aw", @nobits
  .p2align 12
  .global el2_s2_l1
el2_s2_l1:
  .space 4096
  .global el2_monitor_live
  .p2align 2
el2_monitor_live:
  .word 0
