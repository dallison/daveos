//
// timerfd demo: oneshot 100ms relative timer, then read expiration count.
// TIMERFD_CREATE=209, SETTIME=210, READ=5, CLOSE=3, EXIT=12.
// CLOCK_MONOTONIC=1. itimerspec is 32 bytes (4x int64).
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #48

  movz x0, #1                   // CLOCK_MONOTONIC
  movz x1, #0
  movz x16, #209                // TIMERFD_CREATE
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0

  // itimerspec at sp: interval=0, value=100ms
  // layout: it_interval.{sec,nsec}, it_value.{sec,nsec}
  stp xzr, xzr, [sp]            // interval
  stp xzr, xzr, [sp, #16]
  // value.tv_sec = 0
  str xzr, [sp, #16]
  // value.tv_nsec = 100000000 = 0x5f5e100
  movz x0, #0xE100
  movk x0, #0x5F5, lsl #16
  str x0, [sp, #24]

  mov x0, x19
  movz x1, #0                   // relative
  mov x2, sp                    // new
  movz x3, #0                   // old
  movz x16, #210                // SETTIME
  svc #0
  cmp x0, #0
  b.ne fail

  // Block until expiry; expect expirations == 1
  str xzr, [sp, #32]
  mov x0, x19
  add x1, sp, #32
  movz x2, #8
  movz x16, #5                  // READ
  svc #0
  cmp x0, #8
  b.ne fail
  ldr x0, [sp, #32]
  cmp x0, #1
  b.ne fail

  mov x0, x19
  movz x16, #3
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
  .ascii "timerfd ok\n"
