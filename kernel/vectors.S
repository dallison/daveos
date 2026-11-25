//
// AArch64 EL1 exception vectors (VBAR_EL1).
// 16 entries x 0x80 bytes, 2 KiB-aligned.
//

  .section ".text.vectors", "ax"
  .p2align 11
  .global exception_vectors
exception_vectors:

  // Current EL with SP_EL0
  .org exception_vectors + 0x000
  b vec_unexpected_0
  .org exception_vectors + 0x080
  b vec_unexpected_1
  .org exception_vectors + 0x100
  b vec_unexpected_2
  .org exception_vectors + 0x180
  b vec_unexpected_3

  // Current EL with SP_ELx (normal kernel mode)
  .org exception_vectors + 0x200
  b vec_sync_current
  .org exception_vectors + 0x280
  b vec_irq_current
  .org exception_vectors + 0x300
  b vec_unexpected_6
  .org exception_vectors + 0x380
  b vec_unexpected_7

  // Lower EL using AArch64
  .org exception_vectors + 0x400
  b vec_unexpected_8
  .org exception_vectors + 0x480
  b vec_unexpected_9
  .org exception_vectors + 0x500
  b vec_unexpected_10
  .org exception_vectors + 0x580
  b vec_unexpected_11

  // Lower EL using AArch32
  .org exception_vectors + 0x600
  b vec_unexpected_12
  .org exception_vectors + 0x680
  b vec_unexpected_13
  .org exception_vectors + 0x700
  b vec_unexpected_14
  .org exception_vectors + 0x780
  b vec_unexpected_15

  .org exception_vectors + 0x800

  .text
  .global exceptions_init
  .type exceptions_init, @function
exceptions_init:
  adrp x0, exception_vectors
  add x0, x0, :lo12:exception_vectors
  msr VBAR_EL1, x0
  isb
  ret

vec_sync_current:
  // Keep a minimal frame; we are not returning from the C handler.
  mrs x0, ESR_EL1
  mrs x1, FAR_EL1
  mrs x2, ELR_EL1
  bl exception_sync
1:
  wfe
  b 1b

// vec_irq_current lives in context.S (full GP/FP frame + preemptive switch).

.macro UNEXPECTED n
vec_unexpected_\n:
  movz x0, #\n
  mrs x1, ESR_EL1
  mrs x2, FAR_EL1
  mrs x3, ELR_EL1
  bl exception_unexpected
2:
  wfe
  b 2b
.endm

  UNEXPECTED 0
  UNEXPECTED 1
  UNEXPECTED 2
  UNEXPECTED 3
  UNEXPECTED 6
  UNEXPECTED 7
  UNEXPECTED 8
  UNEXPECTED 9
  UNEXPECTED 10
  UNEXPECTED 11
  UNEXPECTED 12
  UNEXPECTED 13
  UNEXPECTED 14
  UNEXPECTED 15
