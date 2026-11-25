//
// DaveOS EL0 CRT0 for C programs linked with libcdaveos.
// Kernel has already set SP; we only need TPIDR_EL0 for __thread errno.
//
  .text
  .global _start
  .global main
  .global _exit
  .type _start, @function
_start:
  adrp x0, __daveos_tls
  add x0, x0, :lo12:__daveos_tls
  msr tpidr_el0, x0

  movz x0, #0
  movz x1, #0
  bl main
  bl _exit
1:
  wfe
  b 1b

  .section .bss, "aw", @nobits
  .align 4
  .global __daveos_tls
__daveos_tls:
  .space 256
