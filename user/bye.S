//
// Second EL0 program: different greeting and exit status, same ABI.
//

  .section ".text.user", "ax"
  .global user_bye
  .type user_bye, @function
  .global user_bye_end
user_bye:
  adr x1, bye_msg
  movz x2, #13                 // strlen("bye from EL0\n")
  movz x0, #1                  // fd
  movz x16, #4                 // DAVE_SYS_WRITE
  svc #0

  movz x0, #42                 // status
  movz x16, #12                // DAVE_SYS_EXIT
  svc #0
1:
  wfe
  b 1b

  .align 3
bye_msg:
  .ascii "bye from EL0\n"
  .align 4
user_bye_end:
