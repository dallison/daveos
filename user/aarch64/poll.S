//
// poll demo: eventfd with init=7 → POLLIN ready immediately.
// POLL=212, EVENTFD=208, CLOSE=3, EXIT=12, WRITE=4.
// pollfd: fd(i32), events(i16), revents(i16) — 8 bytes.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #32

  movz x0, #7                   // initval
  movz x1, #0
  movz x8, #19                // EVENTFD
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0

  // pollfd at sp: fd=x19, events=POLLIN(1), revents=0
  str w19, [sp]
  movz w0, #1                   // POLLIN
  strh w0, [sp, #4]
  strh wzr, [sp, #6]

  mov x0, sp
  movz x1, #1                   // nfds
  // ppoll timeout 0 → timespec{0,0} at sp+16
  str xzr, [sp, #16]
  str xzr, [sp, #24]
  add x2, sp, #16
  mov x3, xzr                  // sigmask
  movz x8, #73                // POLL
  svc #0
  cmp x0, #1
  b.ne fail
  ldrh w0, [sp, #6]             // revents
  tst w0, #1                    // POLLIN
  b.eq fail

  mov x0, x19
  movz x8, #57
  svc #0

  adr x1, ok_msg
  movz x2, #8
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
  .ascii "poll ok\n"
