//
// Trap frame save/restore and scheduling entry points.
// Frame layout must match TrapFrame / TRAP_FRAME_SIZE (0x320) in thread.h.
//

  .text

  .equ TF_X0,    0x000
  .equ TF_X2,    0x010
  .equ TF_X4,    0x020
  .equ TF_X6,    0x030
  .equ TF_X8,    0x040
  .equ TF_X10,   0x050
  .equ TF_X12,   0x060
  .equ TF_X14,   0x070
  .equ TF_X16,   0x080
  .equ TF_X18,   0x090
  .equ TF_X20,   0x0A0
  .equ TF_X22,   0x0B0
  .equ TF_X24,   0x0C0
  .equ TF_X26,   0x0D0
  .equ TF_X28,   0x0E0
  .equ TF_X30,   0x0F0
  .equ TF_ELR,   0x0F8
  .equ TF_SPSR,  0x100
  .equ TF_Q0,    0x110
  .equ TF_FPSR,  0x310
  .equ TF_FPCR,  0x318
  .equ TF_SIZE,  0x320

  // Must match offsetof(CpuLocal, switch_prev) / offsetof(Thread, on_cpu).
  .equ CPU_SWITCH_PREV, 56
  .equ THREAD_ON_CPU,   19

.macro SAVE_TRAP_FRAME
  sub sp, sp, #TF_SIZE
  stp x0, x1, [sp, #TF_X0]
  stp x2, x3, [sp, #TF_X2]
  stp x4, x5, [sp, #TF_X4]
  stp x6, x7, [sp, #TF_X6]
  stp x8, x9, [sp, #TF_X8]
  stp x10, x11, [sp, #TF_X10]
  stp x12, x13, [sp, #TF_X12]
  stp x14, x15, [sp, #TF_X14]
  stp x16, x17, [sp, #TF_X16]
  stp x18, x19, [sp, #TF_X18]
  stp x20, x21, [sp, #TF_X20]
  stp x22, x23, [sp, #TF_X22]
  stp x24, x25, [sp, #TF_X24]
  stp x26, x27, [sp, #TF_X26]
  stp x28, x29, [sp, #TF_X28]
  str x30, [sp, #TF_X30]

  mrs x0, ELR_EL1
  str x0, [sp, #TF_ELR]
  mrs x0, SPSR_EL1
  str x0, [sp, #TF_SPSR]

  stp q0, q1, [sp, #TF_Q0 + 0 * 32]
  stp q2, q3, [sp, #TF_Q0 + 1 * 32]
  stp q4, q5, [sp, #TF_Q0 + 2 * 32]
  stp q6, q7, [sp, #TF_Q0 + 3 * 32]
  stp q8, q9, [sp, #TF_Q0 + 4 * 32]
  stp q10, q11, [sp, #TF_Q0 + 5 * 32]
  stp q12, q13, [sp, #TF_Q0 + 6 * 32]
  stp q14, q15, [sp, #TF_Q0 + 7 * 32]
  stp q16, q17, [sp, #TF_Q0 + 8 * 32]
  stp q18, q19, [sp, #TF_Q0 + 9 * 32]
  stp q20, q21, [sp, #TF_Q0 + 10 * 32]
  stp q22, q23, [sp, #TF_Q0 + 11 * 32]
  stp q24, q25, [sp, #TF_Q0 + 12 * 32]
  stp q26, q27, [sp, #TF_Q0 + 13 * 32]
  stp q28, q29, [sp, #TF_Q0 + 14 * 32]
  stp q30, q31, [sp, #TF_Q0 + 15 * 32]

  mrs x0, fpsr
  str x0, [sp, #TF_FPSR]
  mrs x0, fpcr
  str x0, [sp, #TF_FPCR]
.endm

.macro RESTORE_TRAP_FRAME
  ldr x0, [sp, #TF_FPSR]
  msr fpsr, x0
  ldr x0, [sp, #TF_FPCR]
  msr fpcr, x0

  ldp q0, q1, [sp, #TF_Q0 + 0 * 32]
  ldp q2, q3, [sp, #TF_Q0 + 1 * 32]
  ldp q4, q5, [sp, #TF_Q0 + 2 * 32]
  ldp q6, q7, [sp, #TF_Q0 + 3 * 32]
  ldp q8, q9, [sp, #TF_Q0 + 4 * 32]
  ldp q10, q11, [sp, #TF_Q0 + 5 * 32]
  ldp q12, q13, [sp, #TF_Q0 + 6 * 32]
  ldp q14, q15, [sp, #TF_Q0 + 7 * 32]
  ldp q16, q17, [sp, #TF_Q0 + 8 * 32]
  ldp q18, q19, [sp, #TF_Q0 + 9 * 32]
  ldp q20, q21, [sp, #TF_Q0 + 10 * 32]
  ldp q22, q23, [sp, #TF_Q0 + 11 * 32]
  ldp q24, q25, [sp, #TF_Q0 + 12 * 32]
  ldp q26, q27, [sp, #TF_Q0 + 13 * 32]
  ldp q28, q29, [sp, #TF_Q0 + 14 * 32]
  ldp q30, q31, [sp, #TF_Q0 + 15 * 32]

  ldr x0, [sp, #TF_ELR]
  msr ELR_EL1, x0
  ldr x0, [sp, #TF_SPSR]
  msr SPSR_EL1, x0

  ldr x30, [sp, #TF_X30]
  ldp x28, x29, [sp, #TF_X28]
  ldp x26, x27, [sp, #TF_X26]
  ldp x24, x25, [sp, #TF_X24]
  ldp x22, x23, [sp, #TF_X22]
  ldp x20, x21, [sp, #TF_X20]
  ldp x18, x19, [sp, #TF_X18]
  ldp x16, x17, [sp, #TF_X16]
  ldp x14, x15, [sp, #TF_X14]
  ldp x12, x13, [sp, #TF_X12]
  ldp x10, x11, [sp, #TF_X10]
  ldp x8, x9, [sp, #TF_X8]
  ldp x6, x7, [sp, #TF_X6]
  ldp x4, x5, [sp, #TF_X4]
  ldp x2, x3, [sp, #TF_X2]
  ldp x0, x1, [sp, #TF_X0]
  add sp, sp, #TF_SIZE
.endm

  .global vec_sync_current
  .type vec_sync_current, @function
vec_sync_current:
  .global vec_sync_lower
  .type vec_sync_lower, @function
vec_sync_lower:
  SAVE_TRAP_FRAME
  bl pan_kernel_enter
  mrs x0, ESR_EL1
  mov x1, sp
  bl exception_sync_entry
  mov sp, x0
  b restore_and_eret

  .global vec_irq_current
  .type vec_irq_current, @function
vec_irq_current:
  .global vec_irq_lower
  .type vec_irq_lower, @function
vec_irq_lower:
  SAVE_TRAP_FRAME
  bl pan_kernel_enter
  mov x0, sp
  bl irq_entry
  mov sp, x0
  b restore_and_eret

  .global thread_yield
  .type thread_yield, @function
thread_yield:
  msr DAIFSet, #2
  SAVE_TRAP_FRAME
  // Resume at LR with EL1h and IRQs enabled (not the stale SPSR_EL1).
  str x30, [sp, #TF_ELR]
  mrs x0, NZCV
  movz x1, #5
  orr x0, x0, x1
  str x0, [sp, #TF_SPSR]
  mov x0, sp
  bl sched_yield_switch
  mov sp, x0
  b restore_and_eret

  .global thread_block
  .type thread_block, @function
thread_block:
  /* Match thread_yield: mask IRQs before saving the frame so a tick cannot
   * preempt a thread that has already left THREAD_RUNNING. */
  msr DAIFSet, #2
  SAVE_TRAP_FRAME
  str x30, [sp, #TF_ELR]
  mrs x0, NZCV
  movz x1, #5
  orr x0, x0, x1
  str x0, [sp, #TF_SPSR]
  mov x0, sp
  bl sched_block_switch
  mov sp, x0

restore_and_eret:
  // A blocked syscall can resume in EL1 with IRQs enabled. An IRQ between
  // the writes to ELR_EL1 and SPSR_EL1 would replace the user return PC
  // with a kernel address. ERET restores the incoming frame's IRQ mask.
  msr DAIFSet, #2
  // SP is on the incoming thread now. Let other CPUs run the outgoing one,
  // unless this CPU no longer owns it.
  mrs x1, tpidr_el1
  ldr x2, [x1, #CPU_SWITCH_PREV]
  cbz x2, 1f
  str xzr, [x1, #CPU_SWITCH_PREV]
  ldr w3, [x1]
  add w3, w3, #1
  ldrb w4, [x2, #THREAD_ON_CPU]
  cmp w4, w3
  b.ne 1f
  dmb ish
  strb wzr, [x2, #THREAD_ON_CPU]
1:
  bl pan_eret_prepare
  RESTORE_TRAP_FRAME
  eret
