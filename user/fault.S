//
// EL0 program that touches an unmapped VA to exercise page-fault kill.
//

  .section ".text.user", "ax"
  .global user_fault
  .type user_fault, @function
  .global user_fault_end
user_fault:
  // Announce, then load from 0x80100000 (past code+stack maps).
  adr x1, fault_msg
  movz x2, #15                 // strlen("about to fault\n")
  movz x0, #1
  movz x16, #4                 // DAVE_SYS_WRITE
  svc #0

  movz x0, #0x8010, lsl #16    // 0x80100000
  ldr x1, [x0]                 // data abort → kernel kills process

  movz x0, #0                  // should not reach
  movz x16, #12
  svc #0
1:
  wfe
  b 1b

  .align 3
fault_msg:
  .ascii "about to fault\n"
  .align 4
user_fault_end:
