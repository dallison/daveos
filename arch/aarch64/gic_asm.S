//
// GICv3 CPU interface (ICC_*_EL1) helpers.
//

  .text

  // Enable ICC system-register access (ICC_SRE_EL1.SRE).
  .global gicv3_cpu_sre_enable
  .type gicv3_cpu_sre_enable, @function
gicv3_cpu_sre_enable:
  mrs x0, S3_0_C12_C12_5         // ICC_SRE_EL1
  orr x0, x0, #1                 // SRE
  msr S3_0_C12_C12_5, x0
  isb
  ret

  // ICC_PMR_EL1 = priority mask (x0).
  .global gicv3_cpu_set_pmr
  .type gicv3_cpu_set_pmr, @function
gicv3_cpu_set_pmr:
  msr S3_0_C4_C6_0, x0           // ICC_PMR_EL1
  isb
  ret

  // ICC_BPR1_EL1 = binary point (x0).
  .global gicv3_cpu_set_bpr1
  .type gicv3_cpu_set_bpr1, @function
gicv3_cpu_set_bpr1:
  msr S3_0_C12_C12_3, x0         // ICC_BPR1_EL1
  ret

  // Enable Group-1 signaling (ICC_IGRPEN1_EL1 = 1).
  .global gicv3_cpu_enable_grp1
  .type gicv3_cpu_enable_grp1, @function
gicv3_cpu_enable_grp1:
  movz x0, #1
  msr S3_0_C12_C12_7, x0         // ICC_IGRPEN1_EL1
  isb
  ret

  // uint32_t gicv3_cpu_acknowledge(void) — ICC_IAR1_EL1.
  .global gicv3_cpu_acknowledge
  .type gicv3_cpu_acknowledge, @function
gicv3_cpu_acknowledge:
  mrs x0, S3_0_C12_C12_0         // ICC_IAR1_EL1
  ret

  // void gicv3_send_sgi(uint32_t cpu, uint32_t sgi) — ICC_SGI1R_EL1.
  // QEMU virt MPIDR Aff0 is the CPU index; Aff1–Aff3 are 0.
  .global gicv3_send_sgi
  .type gicv3_send_sgi, @function
gicv3_send_sgi:
  // TargetList = 1 << cpu. The assembler has no register-shift form, so
  // shift the constant one bit at a time.
  mov x2, #1
  cbz x0, 1f
2:
  lsl x2, x2, #1
  sub x0, x0, #1
  cbz x0, 1f
  b 2b
1:
  lsl x1, x1, #24
  orr x0, x2, x1
  msr S3_0_C12_C11_5, x0
  isb
  ret

  // void gicv3_cpu_eoi(uint32_t iar) — ICC_EOIR1_EL1.
  .global gicv3_cpu_eoi
  .type gicv3_cpu_eoi, @function
gicv3_cpu_eoi:
  msr S3_0_C12_C12_1, x0         // ICC_EOIR1_EL1
  isb
  ret
