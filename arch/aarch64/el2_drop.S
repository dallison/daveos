//
// If we entered at EL2 (common after Pi firmware / some U-Boot paths),
// drop to EL1h before enabling the EL1 MMU. Enabling SCTLR_EL1 while still
// executing at EL2 leaves instruction fetch in physical / EL2 regime, so a
// later "higher-half" branch to 0xffffff80_xxxx is taken as a bad PA and hangs.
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

  // Clean EL1 sctlr before eret (MMU/caches off).
  mov x1, xzr
  msr sctlr_el1, x1
  isb

  // SPSR_EL2 = D,A,I,F + EL1h; ELR_EL2 = 1f
  mov x1, #0x3c5
  msr S3_4_C4_C0_0, x1           // SPSR_EL2
  adr x1, 1f
  msr S3_4_C4_C0_1, x1           // ELR_EL2
  eret
1:
2:
  ret
