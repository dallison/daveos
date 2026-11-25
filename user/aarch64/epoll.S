//
// epoll demo: watch eventfd(init=5), wait, expect EPOLLIN + data.
// EPOLL_CREATE1=214, CTL=215, WAIT=216, EVENTFD=208, CLOSE=3, EXIT=12.
// epoll_event: events u32, pad u32, data u64 — 16 bytes.
// EPOLL_CTL_ADD=1, EPOLLIN=1.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #48

  movz x0, #0
  movz x16, #214                // EPOLL_CREATE1
  svc #0
  cmp x0, #0
  b.lt fail
  mov x19, x0                   // epfd

  movz x0, #5
  movz x1, #0
  movz x16, #208                // EVENTFD
  svc #0
  cmp x0, #0
  b.lt fail
  mov x20, x0                   // efd

  // event at sp: events=EPOLLIN, data=0xDEAD
  movz w0, #1
  str w0, [sp]
  str wzr, [sp, #4]
  movz x0, #0xDEAD
  str x0, [sp, #8]

  mov x0, x19
  movz x1, #1                   // ADD
  mov x2, x20
  mov x3, sp
  movz x16, #215                // EPOLL_CTL
  svc #0
  cmp x0, #0
  b.ne fail

  // wait into sp+16
  mov x0, x19
  add x1, sp, #16
  movz x2, #1
  movz x3, #0                   // nonblock
  movz x16, #216                // EPOLL_WAIT
  svc #0
  cmp x0, #1
  b.ne fail
  ldr w0, [sp, #16]             // events
  tst w0, #1
  b.eq fail
  ldr x0, [sp, #24]             // data
  movz x1, #0xDEAD
  cmp x0, x1
  b.ne fail

  mov x0, x20
  movz x16, #3
  svc #0
  mov x0, x19
  movz x16, #3
  svc #0

  adr x1, ok_msg
  movz x2, #9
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
  .ascii "epoll ok\n"
