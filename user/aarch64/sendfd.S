//
// sendfd/recvfd demo: parent creates eventfd(init=9), sends it over a pipe;
// child receives it, reads 9, exits 0.
// PIPE=84, FORK=200, WAITPID=201, EVENTFD=208, SENDFD=217, RECVFD=218,
// CLOSE=3, READ=5, WRITE=4, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #48

  mov x0, sp
  mov x1, xzr                  // pipe2 flags
  movz x8, #59                 // PIPE
  svc #0
  cmp x0, #0
  b.ne fail
  ldr w19, [sp]                 // pipe r
  ldr w20, [sp, #4]             // pipe w

  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220                // FORK
  svc #0
  cbz x0, child

  // Parent: close read end, make eventfd, sendfd, close both, wait.
  mov x0, x19
  movz x8, #57
  svc #0

  movz x0, #9
  movz x1, #0
  movz x8, #19                // EVENTFD
  svc #0
  cmp x0, #0
  b.lt fail
  mov x21, x0                   // efd

  mov x0, x20                   // pipe w
  mov x1, x21                   // efd
  movz x8, #4096                // SENDFD
  svc #0
  cmp x0, #0
  b.ne fail

  mov x0, x21
  movz x8, #57
  svc #0
  mov x0, x20
  movz x8, #57
  svc #0

  movz x0, #0
  add x1, sp, #16
  movz x2, #0                   // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #16]
  cmp w2, #0
  b.ne fail

  adr x1, ok_msg
  movz x2, #10
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

child:
  mov x0, x20
  movz x8, #57                  // close write end
  svc #0

  mov x0, x19
  movz x8, #4097                // RECVFD
  svc #0
  cmp x0, #0
  b.lt child_fail
  mov x21, x0                   // received efd

  mov x0, x19
  movz x8, #57
  svc #0

  str xzr, [sp, #32]
  mov x0, x21
  add x1, sp, #32
  movz x2, #8
  movz x8, #63                  // READ
  svc #0
  cmp x0, #8
  b.ne child_fail
  ldr x0, [sp, #32]
  cmp x0, #9
  b.ne child_fail

  mov x0, x21
  movz x8, #57
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

child_fail:
  movz x0, #1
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
  .ascii "sendfd ok\n"
