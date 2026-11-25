//
// EL0 caught-signal demo: install SIGUSR1 handler, kill(getpid()), yield.
// Delivery runs the handler; handler RETs through USER_SIGTRAMP_BASE
// (kernel RX stub -> SIGRETURN); then exit 0.
// SIGACTION=205, SIGRETURN=206, KILL=204, GETPID=86, YIELD=23.
//

  .text
  .global _start
  .type _start, @function
_start:
  sub sp, sp, #16
  stp xzr, xzr, [sp]           // zero DaveSigaction (handler/mask/flags)
  adr x0, handler
  str x0, [sp]

  movz x0, #10                 // SIGUSR1
  mov x1, sp                   // &act
  movz x2, #0
  movz x16, #205               // DAVEOS_SYS_SIGACTION
  svc #0
  cmp x0, #0
  b.ne fail

  movz x16, #86                // DAVE_SYS_GETPID
  svc #0
  movz x1, #10                 // SIGUSR1
  movz x16, #204               // DAVEOS_SYS_KILL
  svc #0
  cmp x0, #0
  b.ne fail

  // Pending SIGUSR1 is delivered on the way into yield.
  movz x16, #23                // DAVE_SYS_THREAD_YIELD
  svc #0

  // Resumed here after handler + sigreturn.
  adr x1, ok_msg
  movz x2, #13                 // strlen("sighandler ok\n")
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

  .align 2
handler:
  adr x1, caught_msg
  movz x2, #7                  // strlen("caught\n")
  movz x0, #1
  movz x16, #4
  svc #0
  ret                          // -> USER_SIGTRAMP_BASE -> SIGRETURN

  .align 3
caught_msg:
  .ascii "caught\n"
ok_msg:
  .ascii "sighandler ok\n"
