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

  .global cpu_wfi
  .type cpu_wfi, @function
cpu_wfi:
  wfi
  ret

  .global cpu_get_tpidr_el0
  .type cpu_get_tpidr_el0, @function
cpu_get_tpidr_el0:
  mrs x0, TPIDR_EL0
  ret

  .global cpu_set_tpidr_el0
  .type cpu_set_tpidr_el0, @function
cpu_set_tpidr_el0:
  msr TPIDR_EL0, x0
  ret

  .global cpu_get_sp_el0
  .type cpu_get_sp_el0, @function
cpu_get_sp_el0:
  mrs x0, SP_EL0
  ret

  .global cpu_set_sp_el0
  .type cpu_set_sp_el0, @function
cpu_set_sp_el0:
  msr SP_EL0, x0
  ret

  .global cpu_get_far_el1
  .type cpu_get_far_el1, @function
cpu_get_far_el1:
  mrs x0, FAR_EL1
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
