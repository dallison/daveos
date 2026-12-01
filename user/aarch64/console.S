//
// Console stdin demo: poll fd 0 (POLLIN), read 3 bytes, echo to fd 1.
// Kernel queues "ok\n" before launch. POLL=212, READ=5, WRITE=4, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #32

  // pollfd at sp: fd=0, events=POLLIN(1), revents=0
  str wzr, [sp]
  movz w0, #1
  strh w0, [sp, #4]
  strh wzr, [sp, #6]

  mov x0, sp
  movz x1, #1
  // ppoll timeout 0 → timespec{0,0} at sp+16
  str xzr, [sp, #16]
  str xzr, [sp, #24]
  add x2, sp, #16
  mov x3, xzr                  // sigmask
  movz x8, #73                // POLL
  svc #0
  cmp x0, #1
  b.ne fail
  ldrh w0, [sp, #6]
  tst w0, #1                    // POLLIN
  b.eq fail

  movz x0, #0                   // stdin
  add x1, sp, #16
  movz x2, #3
  movz x8, #63                  // READ
  svc #0
  cmp x0, #3
  b.ne fail
  ldrb w0, [sp, #16]
  cmp w0, #'o'
  b.ne fail
  ldrb w0, [sp, #17]
  cmp w0, #'k'
  b.ne fail
  ldrb w0, [sp, #18]
  cmp w0, #10                   // '\n'
  b.ne fail

  movz x0, #1
  add x1, sp, #16
  movz x2, #3
  movz x8, #64                  // WRITE
  svc #0
  cmp x0, #3
  b.ne fail

  // After drain, poll should report no POLLIN.
  str wzr, [sp]
  movz w0, #1
  strh w0, [sp, #4]
  strh wzr, [sp, #6]
  mov x0, sp
  movz x1, #1
  // ppoll timeout 0 → timespec{0,0} at sp+16
  str xzr, [sp, #16]
  str xzr, [sp, #24]
  add x2, sp, #16
  mov x3, xzr                  // sigmask
  movz x8, #73
  svc #0
  cmp x0, #0
  b.ne fail

  adr x1, ok_msg
  movz x2, #11
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

fail:
  movz x0, #1
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

  .align 3
ok_msg:
  .ascii "console ok\n"
