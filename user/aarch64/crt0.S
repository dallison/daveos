//
// DaveOS EL0 CRT0 for C programs linked with libcdaveos.
// Kernel leaves SP at argc; argv and envp follow (Linux aarch64 layout).
//
  .text
  .global _start
  .global main
  .global _exit
  .global __davecc_environ_init
  .type _start, @function
_start:
  adrp x8, __daveos_tls
  add x8, x8, :lo12:__daveos_tls
  msr tpidr_el0, x8

  ldr x0, [sp]                  // argc
  add x1, sp, #8                // argv
  add x2, x0, #1                // argc + 1
  lsl x2, x2, #3
  add x2, x1, x2                // envp = argv + argc + 1

  // __davecc_environ_init(envp)
  mov x19, x0
  mov x20, x1
  mov x0, x2
  bl __davecc_environ_init
  mov x0, x19
  mov x1, x20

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
