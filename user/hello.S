//
// Minimal EL0 ELF: SYS_WRITE a greeting, then SYS_EXIT.
//

  .text
  .global _start
  .type _start, @function
_start:
  adr x1, user_msg
  movz x2, #15                 // strlen("hello from EL0\n")
  movz x0, #1                  // fd
  movz x16, #4                 // DAVE_SYS_WRITE
  svc #0

  movz x0, #0                  // status
  movz x16, #12                // DAVE_SYS_EXIT
  svc #0
1:
  wfe
  b 1b

  .align 3
user_msg:
  .ascii "hello from EL0\n"
