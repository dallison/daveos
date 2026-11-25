//
// eventfd demo: create with init=0, write 7, read back 7.
// EVENTFD=208, WRITE=4, READ=5, CLOSE=3, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #16

  movz x0, #0                   // initval
  movz x1, #0                   // flags
  movz x16, #208                // DAVEOS_SYS_EVENTFD
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0                   // fd

  // value = 7 at [sp]
  movz x0, #7
  str x0, [sp]
  mov x0, x19
  mov x1, sp
  movz x2, #8
  movz x16, #4                  // WRITE
  svc #0
  cmp x0, #8
  b.ne fail

  // clear scratch, then read
  str xzr, [sp]
  mov x0, x19
  mov x1, sp
  movz x2, #8
  movz x16, #5                  // READ
  svc #0
  cmp x0, #8
  b.ne fail
  ldr x0, [sp]
  cmp x0, #7
  b.ne fail

  mov x0, x19
  movz x16, #3                  // CLOSE
  svc #0

  adr x1, ok_msg
  movz x2, #11
  movz x0, #1
  movz x16, #4
  svc #0

  movz x0, #0
  movz x16, #12
  svc #0

fail:
  movz x0, #1
  movz x16, #12
  svc #0
1:
  wfe
  b 1b

  .align 3
ok_msg:
  .ascii "eventfd ok\n"
