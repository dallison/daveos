//
// Generic timer (CNTP) and IRQ mask helpers.
//

  .text

  .global timer_get_freq
  .type timer_get_freq, @function
timer_get_freq:
  mrs x0, CNTFRQ_EL0
  ret

  .global timer_get_count
  .type timer_get_count, @function
timer_get_count:
  mrs x0, CNTPCT_EL0
  ret

  .global timer_program
  .type timer_program, @function
timer_program:
  // x0 = ticks until next interrupt
  msr CNTP_TVAL_EL0, x0
  ret

  .global timer_enable
  .type timer_enable, @function
timer_enable:
  movz x0, #1                    // ENABLE
  msr CNTP_CTL_EL0, x0
  isb
  ret

  // Allow EL0 to read CNTPCT_EL0 / CNTVCT_EL0 (Linux-style vdso).
  .global timer_enable_el0_pct
  .type timer_enable_el0_pct, @function
timer_enable_el0_pct:
  mrs x0, CNTKCTL_EL1
  orr x0, x0, #(1 << 0)          // EL0PCTEN
  orr x0, x0, #(1 << 1)          // EL0VCTEN
  msr CNTKCTL_EL1, x0
  isb
  ret

  .global cpu_enable_irqs
  .type cpu_enable_irqs, @function
cpu_enable_irqs:
  msr DAIFClr, #2                // clear I (IRQ mask)
  ret

  .global cpu_disable_irqs
  .type cpu_disable_irqs, @function
cpu_disable_irqs:
  msr DAIFSet, #2                // set I (IRQ mask)
  ret

  // Nestable IRQ critical section: return prior DAIF, then mask IRQs.
  .global cpu_irq_save
  .type cpu_irq_save, @function
cpu_irq_save:
  mrs x0, DAIF
  msr DAIFSet, #2
  ret

  // Restore DAIF from cpu_irq_save's return value.
  .global cpu_irq_restore
  .type cpu_irq_restore, @function
cpu_irq_restore:
  msr DAIF, x0
  ret

  .global cpu_wait_for_interrupt
  .type cpu_wait_for_interrupt, @function
cpu_wait_for_interrupt:
  wfi
  ret

  // PSCI 0.2 SYSTEM_OFF (0x84000008). Try HVC then SMC; QEMU virt accepts
  // either conduit depending on firmware. Does not return on success.
  .global cpu_power_off
  .type cpu_power_off, @function
cpu_power_off:
  movz w0, #0x0008
  movk w0, #0x8400, lsl #16
  hvc #0
  movz w0, #0x0008
  movk w0, #0x8400, lsl #16
  smc #0
1:
  wfe
  b 1b

  // PSCI 0.2 SYSTEM_RESET (0x84000009).
  .global cpu_reboot
  .type cpu_reboot, @function
cpu_reboot:
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  hvc #0
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  smc #0
1:
  wfe
  b 1b

  .global cpu_get_user_tls
  .type cpu_get_user_tls, @function
cpu_get_user_tls:
  mrs x0, TPIDR_EL0
  ret

  .global cpu_set_user_tls
  .type cpu_set_user_tls, @function
cpu_set_user_tls:
  msr TPIDR_EL0, x0
  ret

  .global cpu_get_user_sp
  .type cpu_get_user_sp, @function
cpu_get_user_sp:
  mrs x0, SP_EL0
  ret

  .global cpu_set_user_sp
  .type cpu_set_user_sp, @function
cpu_set_user_sp:
  msr SP_EL0, x0
  ret

  .global cpu_get_fault_va
  .type cpu_get_fault_va, @function
cpu_get_fault_va:
  mrs x0, FAR_EL1
  ret

  // MDSCR_EL1 = sys_reg(2,0,0,2,2) → S2_0_C0_C2_2 (no MDSCR_EL1 mnemonic).
  .global cpu_mdscr_el1_get
  .type cpu_mdscr_el1_get, @function
cpu_mdscr_el1_get:
  mrs x0, S2_0_C0_C2_2
  ret

  .global cpu_mdscr_el1_set
  .type cpu_mdscr_el1_set, @function
cpu_mdscr_el1_set:
  msr S2_0_C0_C2_2, x0
  isb
  ret

  // Make D-cache stores of instructions visible to I-fetch.
  .global cpu_icache_sync
  .type cpu_icache_sync, @function
cpu_icache_sync:
  dsb sy
  ic iallu
  dsb sy
  isb
  ret
