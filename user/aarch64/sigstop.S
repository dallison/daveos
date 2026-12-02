//
// SIGSTOP / SIGCONT demo: parent stops the child, continues it, then SIGTERM.
// Expected waitpid status = 15 (killed by SIGTERM; WTERMSIG = 15).
//

  .text
  .global _start
  .type _start, @function
_start:
  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220                // FORK
  svc #0
  cmp x0, #0
  b.eq child
  b.lt fail

  // parent: x0 = child pid
  mov x19, x0

  mov x0, x19
  movz x1, #19                  // SIGSTOP
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail

  // Brief sleep so the stop sticks before CONT (50000000 = 0x2faf080).
  sub sp, sp, #16
  stp xzr, xzr, [sp]
  movz x0, #0xF080
  movk x0, #0x2FA, lsl #16
  str x0, [sp, #8]
  mov x0, sp
  movz x1, #0
  movz x8, #4126                 // THREAD_SLEEP
  svc #0
  add sp, sp, #16

  mov x0, x19
  movz x1, #18                  // SIGCONT
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail

  mov x0, x19
  movz x1, #15                  // SIGTERM
  movz x8, #129
  svc #0
  cmp x0, #0
  b.ne fail

  sub sp, sp, #16
  mov x0, x19
  mov x1, sp
  movz x2, #0                   // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260                // WAITPID
  svc #0
  cmp x0, x19
  b.ne fail
  ldr w2, [sp]
  add sp, sp, #16
  cmp w2, #15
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
  // Spin until killed.
  movz x8, #124
  svc #0
  b child

fail:
  movz x0, #1
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

  .align 3
ok_msg:
  .ascii "sigstop ok\n"
