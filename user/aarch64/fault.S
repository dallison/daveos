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
  movz x8, #64                 // DAVE_SYS_WRITE
  svc #0

  // Canonical high hole above the 48-bit user half (never a valid EL0 VA).
  movz x0, #0x1, lsl #48
  ldr x1, [x0]                 // data abort → kernel kills process

  movz x0, #0
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

  .align 3
fault_msg:
  .ascii "about to fault\n"
