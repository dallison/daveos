//
// EL0 ELF that touches an unmapped VA to exercise page-fault kill.
//

  .text
  .global _start
  .type _start, @function
_start:
  adr x1, fault_msg
  movz x2, #15                 // strlen("about to fault\n")
  movz x0, #1
  movz x16, #4                 // DAVE_SYS_WRITE
  svc #0

  movz x0, #0x9000, lsl #16    // 0x90000000 — unmapped (below was sigtramp)
  ldr x1, [x0]                 // data abort → kernel kills process

  movz x0, #0
  movz x16, #12
  svc #0
1:
  wfe
  b 1b

  .align 3
fault_msg:
  .ascii "about to fault\n"
