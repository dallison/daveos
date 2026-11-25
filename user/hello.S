//
// Minimal EL0 program: SYS_WRITE a greeting, then SYS_EXIT.
// Uses the DaveCC guest ABI (number in x16, args in x0–x2).
//

  .section ".text.user", "ax"
  .global user_hello
  .type user_hello, @function
  .global user_hello_end
user_hello:
  // Position-independent: runs after copy to USER_CODE_BASE.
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
  .align 4
user_hello_end:
