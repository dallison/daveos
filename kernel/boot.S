//
// Bare-metal entry for QEMU virt / early Raspberry Pi bring-up.
// Sets SP, enables FP/SIMD for DaveCC libc, then calls main().
// QEMU's ELF loader zeros BSS for us.
//
// DaveCC's assembler only names a few system registers, so CPACR_EL1 is
// emitted as a raw encoding.
//

  .section ".text.boot", "ax"
  .global _start
  .type _start, @function

_start:
  adrp x0, stack_top
  add x0, x0, :lo12:stack_top
  mov sp, x0

  // Enable FP/ASIMD at EL1 (CPACR_EL1.FPEN = 0b11). DaveCC libc may save
  // d0-d7; with FPEN=0 that traps to the unhandled vector.
  .word 0xd5381040          // mrs x0, CPACR_EL1
  orr x0, x0, #(3 << 20)
  .word 0xd5181040          // msr CPACR_EL1, x0
  .word 0xd5033fdf          // isb

  bl main
1:
  wfe
  b 1b

  .section ".bss", "aw", @nobits
  .p2align 4
  .space 65536
  .global stack_top
stack_top:
