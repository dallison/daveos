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

vec_irq_current:
  // Save GP caller-saved state. IRQ path must not call printf (FP unsaved).
  sub sp, sp, #256
  stp x0, x1, [sp, #0]
  stp x2, x3, [sp, #16]
  stp x4, x5, [sp, #32]
  stp x6, x7, [sp, #48]
  stp x8, x9, [sp, #64]
  stp x10, x11, [sp, #80]
  stp x12, x13, [sp, #96]
  stp x14, x15, [sp, #112]
  stp x16, x17, [sp, #128]
  stp x18, x19, [sp, #144]
  stp x29, x30, [sp, #160]

  bl irq_handle

  ldp x29, x30, [sp, #160]
  ldp x18, x19, [sp, #144]
  ldp x16, x17, [sp, #128]
  ldp x14, x15, [sp, #112]
  ldp x12, x13, [sp, #96]
  ldp x10, x11, [sp, #80]
  ldp x8, x9, [sp, #64]
  ldp x6, x7, [sp, #48]
  ldp x4, x5, [sp, #32]
  ldp x2, x3, [sp, #16]
  ldp x0, x1, [sp, #0]
  add sp, sp, #256
  eret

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
