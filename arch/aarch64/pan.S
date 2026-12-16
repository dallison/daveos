//
// Privileged Access Never at exception entry and at ERET.
// TF_SPSR matches context.S / TrapFrame.spsr.
//
// These run with the trap frame at SP. They do not touch the stack: a push
// would look like part of the frame.
//

  .text

  .equ TF_SPSR, 0x100

  // From EL0, software PAN points TTBR0 at the empty root (ASID 0).
  // Hardware PAN is already set by SCTLR_EL1.SPAN on exception entry.
  .global pan_kernel_enter
  .type pan_kernel_enter, @function
pan_kernel_enter:
  adrp x0, g_pan_mode
  add x0, x0, :lo12:g_pan_mode
  ldr w0, [x0]
  cmp w0, #2
  b.ne 9f
  ldr x1, [sp, #TF_SPSR]
  and x1, x1, #0xf
  cbnz x1, 9f
  adrp x2, g_pan_empty_ttbr0
  add x2, x2, :lo12:g_pan_empty_ttbr0
  ldr x2, [x2]
  dsb ish
  msr TTBR0_EL1, x2
  isb
9:
  ret

  // EL0 return installs this CPU's user TTBR0 (ASID 1). EL1 return keeps
  // the empty root, and on hardware PAN forces SPSR.PAN so the kernel
  // thread does not come back with PAN clear.
  .global pan_eret_prepare
  .type pan_eret_prepare, @function
pan_eret_prepare:
  adrp x0, g_pan_mode
  add x0, x0, :lo12:g_pan_mode
  ldr w0, [x0]
  cmp w0, #1
  b.eq 1f
  cmp w0, #2
  b.ne 9f
  ldr x1, [sp, #TF_SPSR]
  and x1, x1, #0xf
  cbnz x1, 2f
  mrs x2, tpidr_el1
  ldr w4, [x2]
  adrp x3, g_pan_ttbr0
  add x3, x3, :lo12:g_pan_ttbr0
  ldr x3, [x3, x4, lsl #3]
  dsb ish
  msr TTBR0_EL1, x3
  isb
  b 9f
2:
  adrp x3, g_pan_empty_ttbr0
  add x3, x3, :lo12:g_pan_empty_ttbr0
  ldr x3, [x3]
  dsb ish
  msr TTBR0_EL1, x3
  isb
  b 9f
1:
  ldr x1, [sp, #TF_SPSR]
  and x2, x1, #0xf
  cbz x2, 9f
  adrp x3, g_pan_spsr_bit
  add x3, x3, :lo12:g_pan_spsr_bit
  ldr x3, [x3]
  orr x1, x1, x3
  str x1, [sp, #TF_SPSR]
9:
  ret

  // One user byte. A fault is resumed at pan_touch_faulted, which returns -1.
  // The first instruction's address is the probe ELR.
  .global pan_touch_user
  .type pan_touch_user, @function
pan_touch_user:
  ldrb w0, [x0]
  ret

  .global pan_touch_faulted
  .type pan_touch_faulted, @function
pan_touch_faulted:
  movn w0, #0
  ret

  // TTBR0 write without a TLB invalidation. Software PAN uses a distinct
  // ASID for the empty root, so the old user entries simply stop matching.
  .global mmu_set_ttbr0
  .type mmu_set_ttbr0, @function
mmu_set_ttbr0:
  dsb ish
  msr TTBR0_EL1, x0
  isb
  ret
