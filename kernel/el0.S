//
// Drop to EL0 and resume the kernel when the user process exits.
//

  .text

  .global enter_el0
  .type enter_el0, @function
enter_el0:
  // x0 = entry, x1 = user_sp_top, x2 = arg
  // Preserve the full AAPCS64 callee-saved set; EL0 + exception handlers
  // may clobber x19–x28 before el0_resume_kernel returns.
  sub sp, sp, #96
  stp x19, x20, [sp, #0]
  stp x21, x22, [sp, #16]
  stp x23, x24, [sp, #32]
  stp x25, x26, [sp, #48]
  stp x27, x28, [sp, #64]
  stp x29, x30, [sp, #80]

  adrp x3, el0_kernel_sp
  add x3, x3, :lo12:el0_kernel_sp
  mov x4, sp
  str x4, [x3]

  msr SP_EL0, x1
  msr ELR_EL1, x0
  // SPSR: EL0t (M=0), DAIF clear → IRQs enabled in user mode.
  movz x0, #0
  msr SPSR_EL1, x0
  mov x0, x2                 // user x0 = arg
  movz x1, #0
  movz x2, #0
  movz x3, #0
  movz x16, #0
  isb
  eret

  .global el0_resume_kernel
  .type el0_resume_kernel, @function
el0_resume_kernel:
  adrp x0, el0_kernel_sp
  add x0, x0, :lo12:el0_kernel_sp
  ldr x0, [x0]
  mov sp, x0
  ldp x19, x20, [sp, #0]
  ldp x21, x22, [sp, #16]
  ldp x23, x24, [sp, #32]
  ldp x25, x26, [sp, #48]
  ldp x27, x28, [sp, #64]
  ldp x29, x30, [sp, #80]
  add sp, sp, #96
  // Exception entry masked IRQs; restore for the kernel caller.
  msr DAIFClr, #2
  movz x0, #0
  ret

  .section ".bss", "aw", @nobits
  .p2align 3
  .global el0_kernel_sp
el0_kernel_sp:
  .space 8
