//
// DaveOS EL0 CRT0 for C/C++ programs linked with libcdaveos.
// Kernel leaves SP at argc; argv and envp follow (Linux aarch64 layout).
//
  .text
  .global _start
  .global main
  .global _exit
  .global __davecc_environ_init
  .global __davecc_program_init
  .type _start, @function
_start:
  // TPIDR_EL0 is set by the kernel from the process TLS block.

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

  // C++ global constructors / .init_array (and preinit).
  bl __davecc_program_init

  mov x0, x19
  mov x1, x20
  bl main
  // Prefer exit() so fini arrays / atexit run; fall back to _exit.
  bl exit
  bl _exit
1:
  wfe
  b 1b
